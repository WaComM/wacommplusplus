//
// Created by Raffaele Montella on 12/5/20.
//

#include "Wacomm.hpp"
#include "Concentration.hpp"

#include <chrono>
#include <cmath>
#include <iomanip>
#include <thread>
#ifdef __linux__
#include <sched.h>
#endif
#include <utility>
#include "OceanModelAdapters/ROMSAdapter.hpp"
#include "JulianDate.hpp"
#include "NumericalHelpers.hpp"
#include "ResourceLimits.hpp"
#include "Provenance.hpp"

#ifdef USE_OMP
#include <omp.h>
#endif

#if defined(USE_MPI) || defined(USE_EMPI)
#include "MpiHelpers.hpp"
#endif
#include "ParallelOutput.hpp"

#ifdef USE_EMPI
extern "C" {
#include <empi.h>
}
#endif

#ifdef USE_CUDA
#include <cuda.h>
#include <cuda_runtime_api.h>
#include "cuda/kernel.h"


#define gpuErrchk(ans) { gpuAssert((ans), __FILE__, __LINE__); }
inline void gpuAssert(cudaError_t code, const char *file, int line, bool abort=true)
{
   if (code != cudaSuccess) 
   {
      fprintf(stderr,"CUDA ERROR: %s %s %d\n", cudaGetErrorString(code), file, line);
      if (abort) exit(code);
   }
}
#endif

Wacomm::Wacomm(std::shared_ptr<Config> config,
               std::shared_ptr<OceanModelAdapter> oceanModelAdapter,
               std::shared_ptr<Sources> sources,
               std::shared_ptr<Particles> particles,
               std::shared_ptr<WeatherModelAdapter> weatherModelAdapter,
               std::shared_ptr<WaveModelAdapter> waveModelAdapter,
               std::shared_ptr<OutputWriter> outputWriter,
               std::shared_ptr<DeviceForcing> deviceForcing) :
               config(std::move(config)),
               oceanModelAdapter(std::move(oceanModelAdapter)),
               sources(std::move(sources)),
               particles(std::move(particles)),
               weatherModelAdapter(std::move(weatherModelAdapter)),
               waveModelAdapter(std::move(waveModelAdapter)),
               outputWriter(std::move(outputWriter)),
               deviceForcing(std::move(deviceForcing)) {

    logger = log4cplus::Logger::getInstance(LOG4CPLUS_TEXT("WaComM"));

    // Without a shared writer, publish synchronously as the original implementation
    if (!this->outputWriter) {
        this->outputWriter = std::make_shared<OutputWriter>(OutputWriter::Options());
    }

    // Without a run-level device forcing, the window is still uploaded once but nothing is reused
    if (!this->deviceForcing) {
        this->deviceForcing = std::make_shared<DeviceForcing>();
    }
    auto validateEnvironment=[this](auto adapter,const char *name) {
        if (!adapter) return;
        if (adapter->Time().Nx()!=this->oceanModelAdapter->OceanTime().Nx() ||
            adapter->Lon().Nx()!=this->oceanModelAdapter->Lon().Nx() || adapter->Lon().Ny()!=this->oceanModelAdapter->Lon().Ny())
            throw std::runtime_error(std::string(name) + " forcing dimensions do not match the ocean particle grid");
        for (int t=0;t<adapter->Time().Nx();t++)
            if (std::abs(adapter->Time()(t)-this->oceanModelAdapter->OceanTime()(t))>1.e-6)
                throw std::runtime_error(std::string(name) + " forcing times do not match ocean_time");
        for (int j=0;j<adapter->Lon().Nx();j++) for (int i=0;i<adapter->Lon().Ny();i++)
            if (std::abs(adapter->Lon()(j,i)-this->oceanModelAdapter->Lon()(j,i))>1.e-8 ||
                std::abs(adapter->Lat()(j,i)-this->oceanModelAdapter->Lat()(j,i))>1.e-8)
                throw std::runtime_error(std::string(name) + " coordinates do not match the ocean particle grid; regridding is required");
    };
    validateEnvironment(this->weatherModelAdapter,"Weather");
    validateEnvironment(this->waveModelAdapter,"Wave");
    //cout << "Wacomm::Wacomm oceanModelAdapter->H()(650,550):" << oceanModelAdapter->H()(650,550) << endl;

}

int Wacomm::run(double &time, double&part, double&cuda, int &nParticles, int &idx)
{
    LOG4CPLUS_DEBUG(logger,"Dry mode:" << config->Dry() );
    int num_gpus=0;
    int world_size=1, world_rank=0;

#ifdef USE_MPI
    // Get the size of the MPI world (the number of available processors)
    MPI_Comm_size(MPI_COMM_WORLD, &world_size);

    // Get the number of the current MPI processor
    MPI_Comm_rank(MPI_COMM_WORLD, &world_rank);
#endif

#ifdef USE_EMPI
    // Get the number of involved processes
    MPI_Comm_size(ADM_COMM_WORLD, &world_size);

    // Get the number of the current process (world_rank=0 is for the main process)
    MPI_Comm_rank(ADM_COMM_WORLD, &world_rank);

    int procs_hint = 0;
    int excl_nodes_hint = 0;
    //if (part > 20000){
    //    procs_hint = -1;
    //    excl_nodes_hint = 0;
    //    ADM_RegisterSysAttributesInt ("ADM_GLOBAL_HINT_NUM_PROCESS", &procs_hint);
    //    ADM_RegisterSysAttributesInt ("ADM_GLOBAL_HINT_EXCL_NODES", &excl_nodes_hint);
    //} else if (part <= 15000) {
    //    procs_hint = 1;
    //    excl_nodes_hint = 0;
    //    ADM_RegisterSysAttributesInt ("ADM_GLOBAL_HINT_NUM_PROCESS", &procs_hint);
    //    ADM_RegisterSysAttributesInt ("ADM_GLOBAL_HINT_EXCL_NODES", &excl_nodes_hint);
    //}

    if (time > 2000) {
	    procs_hint = 1;
        excl_nodes_hint = 0;
        ADM_RegisterSysAttributesInt ("ADM_GLOBAL_HINT_NUM_PROCESS", &procs_hint);
        ADM_RegisterSysAttributesInt ("ADM_GLOBAL_HINT_EXCL_NODES", &excl_nodes_hint);
    }

    /* start malelability region */
    ADM_MalleableRegion (ADM_SERVICE_START);
#endif

#ifdef USE_CUDA
    // Get the number of available GPU devices
    cudaError_t err = cudaGetDeviceCount(&num_gpus);

    // Check if a GPU is available
    if (num_gpus <= 0 || err != cudaSuccess) {

        // If a GPU is not present, or a problem occurred, set the number of GPUs as 0;
        num_gpus = 0;
    }

    // Without a run-level assignment this process uses every visible device
    if (num_gpus > 0 && deviceForcing->devices.empty()) {
        deviceForcing->devices = NumericalHelpers::deviceAssignment(num_gpus, 0, 1);
    }

    // From here on, num_gpus counts the devices this process uses
    if (num_gpus > 0) num_gpus = (int) deviceForcing->devices.size();
#endif

    // Get the size of the time axis
    size_t ocean_time=oceanModelAdapter->OceanTime().Nx();

    if (ocean_time<2) {
        LOG4CPLUS_WARN(logger,"The forcing window does not contain a physical time interval; skipping it");

        // The next window does not continue the resident one
        deviceForcing->records=0;
        return 0;
    }

    // Get the size of the vertical axis
    size_t s_rho=oceanModelAdapter->SRho().Nx();

    // Get the size of the south-north axis
    size_t eta_rho=oceanModelAdapter->Mask().Nx();

    // Get the size of the west-east axis
    size_t xi_rho=oceanModelAdapter->Mask().Ny();

    // Check if this is the main processor
    if (world_rank==0) {
        // Print some diagnostics
        LOG4CPLUS_INFO(logger, "ocean_time:" + std::to_string(ocean_time));
        LOG4CPLUS_INFO(logger, "s_rho:" + std::to_string(s_rho));
        LOG4CPLUS_INFO(logger, "eta_rho:" + std::to_string(eta_rho) + " xi_rho:" + std::to_string(xi_rho));
    }

    // Define the final concentration matrix (shared: an asynchronous write keeps it alive)
    auto concentration=std::make_shared<Array4<float>>(ocean_time,s_rho,eta_rho,xi_rho,0,-(int)s_rho+1,0,0);
    Array4<float> &conc=*concentration;

    // Set the concentration matrix to 0
    #pragma omp parallel for collapse(4) default(none) shared(ocean_time, s_rho, eta_rho, xi_rho, conc)
    for (int t=0;t<ocean_time;t++) {
        for (int k=-(int)s_rho+1; k<=0; k++) {
            for (int j=0; j<eta_rho; j++) {
                for (int i=0; i<xi_rho; i++) {
                    conc(t,k,j,i)=0;
                }
            }
        }
    }

    // Land cells of the particle grid, masked in every level of each concentration time
    vector<std::pair<int,int>> landCells;
    if (world_rank==0 && config->MaskOutput()) {
        for (int j=0; j<eta_rho; j++) {
            for (int i=0; i<xi_rho; i++) {
                if (oceanModelAdapter->Mask()(j, i) != 1) landCells.emplace_back(j, i);
            }
        }
    }

    // Define a gregorian calendar
    Calendar cal;

    // The window's forcing is uploaded to the GPUs in its first solver interval
    bool forcingResident=false;

    // For each element in the time axis
    int ocean_time_direction=config->Backward() ? -1 : 1;
    int ocean_time_first=config->Backward() ? (int)ocean_time - 1 : 0;
    for (int ocean_time_idx = ocean_time_first;
         ocean_time_idx >= 0 && ocean_time_idx < ocean_time &&
         ocean_time_idx+ocean_time_direction >= 0 && ocean_time_idx+ocean_time_direction < ocean_time;
         ocean_time_idx += ocean_time_direction) {

        double intervalStart=oceanModelAdapter->OceanTime()(ocean_time_idx);
        double intervalEnd=oceanModelAdapter->OceanTime()(ocean_time_idx+ocean_time_direction);
        if (!NumericalHelpers::activeInterval(intervalStart,intervalEnd,config->RestartCheckpoint()))
            continue;

        // Exclude forcing preparation on every rank from the solver interval timing.
#ifdef USE_MPI
        MPI_Barrier(MPI_COMM_WORLD);
#endif
#ifdef USE_EMPI
        MPI_Barrier(ADM_COMM_WORLD);
#endif
        // Record start time
        auto start = std::chrono::steady_clock::now();

#if defined(USE_MPI) || defined(USE_EMPI)
        // Define a vector of integers hosting the number of particles for each processor
        std::unique_ptr<int[]> send_counts = std::make_unique<int[]>(world_size);

        // Define a vector of integers hosting the displacement o
        std::unique_ptr<int[]> displs = std::make_unique<int[]>(world_size);

        // Define the sending buffer
        std::unique_ptr<struct particle_data[]> sendbuf;

        // Define the receiving buffer
        std::unique_ptr<struct particle_data[]> recvbuf;

        // Rank-0 distribution (packing, scatter, local unpacking) and collection (gather, unpacking) times
        auto distributeStart = std::chrono::steady_clock::now();
#endif
        /*
         * Pointer to the local particles vector:
         * Processor 0: points to the whole particles data structure
         * Processor >0: points to the locala particles data structure
         */
        Particles *pLocalParticles;

#if defined(USE_EMPI)
        MPI_Barrier (ADM_COMM_WORLD);
#endif

        // Check if the processor is the number 0
        if (world_rank == 0) {
            
            // Time in "seconds since 1968-05-23 00:00:00"
            double modJulian = oceanModelAdapter->OceanTime()(ocean_time_idx);

            // Convert time in days based
            modJulian = modJulian / 86400;

            JulianDate::fromModJulian(modJulian, cal);

            LOG4CPLUS_INFO(logger, "Simulating:" << oceanModelAdapter->OceanTime()(ocean_time_idx) << " - "
                                                 << cal.asNCEPdate());
            LOG4CPLUS_INFO(logger, "Sources:" << sources->size());

            // Get the number of particles
            size_t nParticles0 = particles->size();

            bool emitSources=!config->Backward() &&
                    NumericalHelpers::emitAtIntervalStart(intervalStart,config->RestartCheckpoint());
            if (emitSources)
                sources->emit(config,particles,intervalStart,intervalEnd);

            // Get the total number of particles: every MPI count and displacement below is bounded by it
            try {
                nParticles = ResourceLimits::particleCount(particles->size(), "The particle count");
            } catch (const std::exception &e) {
                LOG4CPLUS_ERROR(logger, e.what());
                throw;
            }

            LOG4CPLUS_INFO(logger, "Emitted particles: " << (nParticles-nParticles0) << " Total particles: " << nParticles);

#if defined(USE_MPI) || defined(USE_EMPI)
            // Particles are stored in emission order, so contiguous blocks would give the oldest
            // particles (a full interval each) to the first ranks: interleave them instead
            // For each process...
            for (int i = 0; i < world_size; i++) {

                // Set the number of particles per process
                send_counts.get()[i] = (int)NumericalHelpers::interleavedCount(nParticles, world_size, i);

                // Set the displacement if terms of particle_data size
                displs.get()[i] = (int)NumericalHelpers::interleavedOffset(nParticles, world_size, i);

                LOG4CPLUS_DEBUG(logger, world_rank << ": send_counts[" << i << "]=" << send_counts.get()[i] << " displ[" << i << "]=" << displs.get()[i]);
            }

            // Prepare a buffer of particle_data
            distributeStart = std::chrono::steady_clock::now();
            sendbuf=std::make_unique<struct particle_data[]>(nParticles);
            struct particle_data *packed=sendbuf.get();
            int packSize=world_size;
            Particles *allParticles=particles.get();

            // For each particle...
            #pragma omp parallel for default(none) shared(nParticles, packSize, packed, allParticles)
            for (int idx=0;idx<nParticles;idx++) {

                // Copy data into the buffer slot of its process
                packed[NumericalHelpers::interleavedSlot(idx, nParticles, packSize)]=allParticles->at(idx).data();
            }
#endif
        }

#if defined(USE_MPI)
        // Broadcast the number of particles for each processor
        MPI_Bcast(send_counts.get(),world_size,MPI_INT,0,MPI_COMM_WORLD);
#endif

#if defined(USE_EMPI)
        // Broadcast the number of particles for each processor
        MPI_Bcast(send_counts.get(),world_size,MPI_INT,0,ADM_COMM_WORLD);
#endif

#if defined(USE_MPI) || defined(USE_EMPI)
        // Get the numeber of particles to process for the current processor
        int particlesToProcess=send_counts.get()[world_rank];

        LOG4CPLUS_DEBUG(logger, world_rank << ":" << " particlesToProcess:" << particlesToProcess);

        // Allocate the receiving buffer
        recvbuf=std::make_unique<particle_data[]>(particlesToProcess);

        // Define a variable that will contain the mpiError
        int mpiError;

        // Define a MPI struct miming particle_data struct
        MPI_Datatype mpiParticleData=MpiHelpers::particleDataType();

#if defined(USE_MPI)
        // Distribute to all processes the send buffer
        mpiError=MPI_Scatterv(sendbuf.get(), send_counts.get(), displs.get(), mpiParticleData,
                     recvbuf.get(), particlesToProcess, mpiParticleData, 0, MPI_COMM_WORLD);
#endif

#if defined(USE_EMPI)
        // Distribute to all processes the send buffer
        mpiError=MPI_Scatterv(sendbuf.get(), send_counts.get(), displs.get(), mpiParticleData,
                     recvbuf.get(), particlesToProcess, mpiParticleData, 0, ADM_COMM_WORLD);
#endif

        LOG4CPLUS_DEBUG(logger, world_rank << ": mpiError=" << mpiError);

        // Define a container for the particles that the current processor must process
        Particles localParticles;

        // Copies of one particle share its logger: constructing each particle would look the logger up
        // under the log4cplus hierarchy lock, serializing the loop below
        if (particlesToProcess>0) {
            localParticles.resize(particlesToProcess, Particle(recvbuf[0]));
        }
        struct particle_data *received=recvbuf.get();

        // For each particle to process
        #pragma omp parallel for default(none) shared(particlesToProcess, received, localParticles)
        for (int idx=0;idx<particlesToProcess;idx++) {

            // Read the particle from the receiving buffer
            localParticles[idx].data(received[idx]);
        }

        // Get the pointer to the local container
        pLocalParticles=&localParticles;

        if (world_rank==0) {
            std::chrono::duration<double> distribute = std::chrono::steady_clock::now() - distributeStart;
            LOG4CPLUS_INFO(logger, "DISTRIBUTE sec: " << distribute.count());
        }
#else
        // Get the pointer to the particles' container
        pLocalParticles = particles.get();
#endif
        LOG4CPLUS_INFO(logger, world_rank << ": Local particles:" << pLocalParticles->size());

	    struct particle_data *particlesHost;

#ifdef USE_CUDA
        // Check if the number of GPUs is more than 0
        if (num_gpus>0) {

            // Make the window's forcing resident once, inside the first solver interval that uses it
            if (!forcingResident) {
                double seconds=uploadForcing(num_gpus);
                forcingResident=true;
                LOG4CPLUS_INFO(logger, "CUDA HOST2DEV sec: " << seconds << " records: " << deviceForcing->records
                                       << " reused: " << (deviceForcing->reuseBoundary ? 1 : 0));
            }

            // The size of the particle_data struct in bytes
            int itemSize = sizeof(struct particle_data);

            // Create a host copy of the particles data
            particlesHost = (struct particle_data*)malloc(pLocalParticles->size() * itemSize);

            // Copy each particle
            size_t localCount = pLocalParticles->size();
            #pragma omp parallel for default(none) shared(localCount, pLocalParticles, particlesHost)
            for (long i = 0; i < (long) localCount; i++) {
                particlesHost[i] = pLocalParticles->at(i).data();
            }
        }
#endif
        // Record start time
        auto startLocal = std::chrono::high_resolution_clock::now();

        // Device time of each GPU section (milliseconds)
        vector<float> time_array(std::max(1,num_gpus),0);

        // Check if no GPU is available
        if (num_gpus<=0) {

            size_t localCount = pLocalParticles->size();

            /*
             * Particles carry different amounts of work in one interval (newly emitted particles start
             * part-way through it, stranded or dead ones stop early), so the threads take small chunks
             * dynamically. Each update depends only on its own particle and identity-keyed random
             * numbers, so the schedule does not change the result.
             */
            #pragma omp parallel for schedule(dynamic, 64) default(none) shared(localCount, config, pLocalParticles, ocean_time_idx, oceanModelAdapter, weatherModelAdapter, waveModelAdapter)
            // For each particle...
            for (long idx = 0; idx < (long) localCount; idx++) {

                // Move the particle
                pLocalParticles->at(idx).move(config->dataptr(),
                    ocean_time_idx,
                    oceanModelAdapter->OceanTime(),
                    oceanModelAdapter->Mask(),
                    oceanModelAdapter->LonRad(),
                    oceanModelAdapter->LatRad(),
                    oceanModelAdapter->SW(),
                    oceanModelAdapter->DepthIntervals(),
                    oceanModelAdapter->H(),
                    oceanModelAdapter->Zeta(),
                    oceanModelAdapter->U(),
                    oceanModelAdapter->V(),
                    oceanModelAdapter->W(),
                    oceanModelAdapter->AKT(),
                    weatherModelAdapter ? &weatherModelAdapter->WindU10() : nullptr,
                    weatherModelAdapter ? &weatherModelAdapter->WindV10() : nullptr,
                    waveModelAdapter ? &waveModelAdapter->StokesU() : nullptr,
                    waveModelAdapter ? &waveModelAdapter->StokesV() : nullptr
                );
            }
        }
#ifdef USE_CUDA
        else {
            /*
             * Each GPU moves one contiguous section of the local particles with a single kernel launch
             * on its own stream. The particle update depends only on the particle state and its
             * identity-keyed random numbers, so the section layout does not change the result.
             */
            size_t localCount = pLocalParticles->size();

            // Device sections, streams, and events, one per GPU
            vector<struct particle_data *> sectionDevice(num_gpus, nullptr);
            vector<cudaStream_t> streams(num_gpus);
            vector<cudaEvent_t> starts(num_gpus), stops(num_gpus);

            // Upload and launch on every GPU before waiting on any of them
            for (int gidx = 0; gidx < num_gpus; gidx++) {
                size_t count = NumericalHelpers::partitionCount(localCount, num_gpus, gidx);
                size_t offset = NumericalHelpers::partitionOffset(localCount, num_gpus, gidx);

                gpuErrchk(cudaSetDevice(deviceForcing->devices[gidx]));
                gpuErrchk(cudaStreamCreate(&streams[gidx]));
                gpuErrchk(cudaEventCreate(&starts[gidx]));
                gpuErrchk(cudaEventCreate(&stops[gidx]));
                gpuErrchk(cudaEventRecord(starts[gidx], streams[gidx]));

                if (count > 0) {
                    gpuErrchk(cudaMalloc((void **) &(sectionDevice[gidx]), count * sizeof(struct particle_data)));
                    gpuErrchk(cudaMemcpyAsync(sectionDevice[gidx], &particlesHost[offset], count * sizeof(struct particle_data),
                                              cudaMemcpyHostToDevice, streams[gidx]));

                    gpuErrchk(cudaMoveParticle(deviceForcing->gpus[gidx].configDevice,
                        sectionDevice[gidx],
                        ocean_time_idx,
                        oceanModelAdapter->OceanTime().Nx(),
                        oceanModelAdapter->SW().Nx(),
                        oceanModelAdapter->SRho().Nx(),
                        oceanModelAdapter->Mask().Nx(),
                        oceanModelAdapter->Mask().Ny(),
                        deviceForcing->gpus[gidx].oceanTimeDevice,
                        deviceForcing->gpus[gidx].maskDevice,
                        deviceForcing->gpus[gidx].lonRadDevice,
                        deviceForcing->gpus[gidx].latRadDevice,
                        deviceForcing->gpus[gidx].depthIntervalsDevice,
                        deviceForcing->gpus[gidx].hDevice,
                        deviceForcing->gpus[gidx].zetaDevice,
                        deviceForcing->gpus[gidx].uDevice,
                        deviceForcing->gpus[gidx].vDevice,
                        deviceForcing->gpus[gidx].wDevice,
                        deviceForcing->gpus[gidx].aktDevice,
                        deviceForcing->gpus[gidx].windU10Device,
                        deviceForcing->gpus[gidx].windV10Device,
                        deviceForcing->gpus[gidx].stokesUDevice,
                        deviceForcing->gpus[gidx].stokesVDevice,
                        (int) count, 0, gidx, streams[gidx]));
                }
            }

            // Download each section once its GPU has finished
            for (int gidx = 0; gidx < num_gpus; gidx++) {
                size_t count = NumericalHelpers::partitionCount(localCount, num_gpus, gidx);
                size_t offset = NumericalHelpers::partitionOffset(localCount, num_gpus, gidx);

                gpuErrchk(cudaSetDevice(deviceForcing->devices[gidx]));
                if (count > 0) {
                    gpuErrchk(cudaMemcpyAsync(&particlesHost[offset], sectionDevice[gidx], count * sizeof(struct particle_data),
                                              cudaMemcpyDeviceToHost, streams[gidx]));
                }
                gpuErrchk(cudaEventRecord(stops[gidx], streams[gidx]));
                gpuErrchk(cudaStreamSynchronize(streams[gidx]));
                gpuErrchk(cudaEventElapsedTime(&time_array[gidx], starts[gidx], stops[gidx]));

                if (sectionDevice[gidx]) gpuErrchk(cudaFree(sectionDevice[gidx]));
                gpuErrchk(cudaEventDestroy(starts[gidx]));
                gpuErrchk(cudaEventDestroy(stops[gidx]));
                gpuErrchk(cudaStreamDestroy(streams[gidx]));
            }

            // Copy the moved particles back to the local processor particles
            #pragma omp parallel for default(none) shared(localCount, pLocalParticles, particlesHost)
            for (long idx = 0; idx < (long) localCount; idx++) {
                pLocalParticles->at(idx).data(particlesHost[idx]);
            }
        }
#endif

        // Record end time
        auto finishLocal = std::chrono::high_resolution_clock::now();

#if defined(USE_MPI) || defined(USE_EMPI)
        // Collection includes the wait for the slowest rank inside the gather
        auto collectStart = std::chrono::steady_clock::now();

        // For each particle processed by the current process...
        #pragma omp parallel for default(none) shared(particlesToProcess, received, localParticles)
        for (int idx=0;idx<particlesToProcess;idx++) {
            // Copy the particle data in the receivig buffer
            received[idx]=localParticles[idx].data();
        }

#if defined(USE_MPI)
        // Send the receiving buffer to the process with world_rank==0
        MPI_Gatherv(recvbuf.get(), send_counts.get()[world_rank],mpiParticleData,
                    sendbuf.get(),send_counts.get(),displs.get(),mpiParticleData,0,MPI_COMM_WORLD);
#endif

#if defined(USE_EMPI)
        // Send the receiving buffer to the process with world_rank==0
        MPI_Gatherv(recvbuf.get(), send_counts.get()[world_rank],mpiParticleData,
                    sendbuf.get(),send_counts.get(),displs.get(),mpiParticleData,0,ADM_COMM_WORLD);
#endif

        // Remove the MPI Data type
        MPI_Type_free(&mpiParticleData);
#endif

#ifdef USE_CUDA
        if (num_gpus>0) {
            free(particlesHost);
        }
#endif
        // Check if the current process is the world_rank==0
        if (world_rank==0) {
            int concentrationTimeIdx=ocean_time_idx+ocean_time_direction;
            // Calculate the local wall clock
            std::chrono::duration<double> elapsedLocal = finishLocal - startLocal;

            // Calculate the local particles per second
            double nParticlesPerSecondLocal = pLocalParticles->size() / elapsedLocal.count();
            double elapsTime = elapsedLocal.count();

            if (num_gpus <= 0)
                cuda +=elapsTime;

#ifdef USE_CUDA
            // Without a visible GPU the host timing above already applies
            if (num_gpus > 0) {
                float cuda_time = 0;
                for (int j=0; j< num_gpus; j++){
                    // Device time of the section: particle upload, kernel, and particle download
                    LOG4CPLUS_INFO(logger, "GPU Processed in sec: " << time_array[j] / 1000);
                    cuda_time += time_array[j] / 1000;
                }
                double averageCudaTime=cuda_time/num_gpus;
                cuda += averageCudaTime;

                nParticlesPerSecondLocal = pLocalParticles->size() / averageCudaTime;
                elapsTime = averageCudaTime;
            }
#endif

            // Calculate the local particles per second
            LOG4CPLUS_INFO(logger, "Locally processed " << pLocalParticles->size() << " in " << elapsTime
                                                        << " seconds (" << nParticlesPerSecondLocal
                                                        << " particles/second).");

#if defined(USE_MPI) || defined(USE_EMPI)
            int nGathered=(int)particles->size();
            struct particle_data *gathered=sendbuf.get();
            int unpackSize=world_size;
            Particles *allParticles=particles.get();

            // For each particle...
            #pragma omp parallel for default(none) shared(nGathered, unpackSize, gathered, allParticles)
            for (int idx = 0; idx < nGathered; idx++) {
                // Copy the particle status from its slot in the sending buffer, restoring the emission order
                allParticles->at(idx).data(gathered[NumericalHelpers::interleavedSlot(idx, nGathered, unpackSize)]);
            }
            std::chrono::duration<double> collect = std::chrono::steady_clock::now() - collectStart;
            LOG4CPLUS_INFO(logger, "COLLECT sec: " << collect.count());
#endif
            // Get the old number of particles
            size_t nParticles0 = particles->size();

            // Remove dead particles
            particles->erase(std::remove_if(particles->begin(), particles->end(),
                                            [](const Particle &particle) { return !particle.isAlive(); }),
                             particles->end());

            size_t nParticles = particles->size();
            LOG4CPLUS_INFO(logger, "Removed particles: " << (nParticles0 - nParticles) << " Particles: " << nParticles);

            LOG4CPLUS_INFO(logger, "Evaluate concentration");

            auto _str = std::chrono::high_resolution_clock::now();

            Concentration::evaluate(particles.get(), concentrationTimeIdx, s_rho, eta_rho, xi_rho, conc);

            if (config->MaskOutput()) {
                long nLand = (long) landCells.size();

                // Mask all grid cells belonging to the land
                #pragma omp parallel for collapse(2) default(none) shared(concentrationTimeIdx, s_rho, nLand, landCells, conc)
                // For each level...
                for (long k = -(long) s_rho + 1; k <= 0; k++) {

                    // For each land cell...
                    for (long c = 0; c < nLand; c++) {

                        // Mask the cell
                        conc(concentrationTimeIdx, (int) k, landCells[c].first, landCells[c].second) = 1e37;
                    }
                }
            }
            auto _stp = std::chrono::high_resolution_clock::now();
            std::chrono::duration<double> _elap = _stp - _str;
            LOG4CPLUS_INFO(logger, "EVALUATE sec: " << _elap.count());
        }

        // Check if this is the process with world_rank==0
        if (world_rank==0) {

            // Record the process with world_rank==0 end time
            auto finish = std::chrono::steady_clock::now();

            // Calculate the wall clock
            std::chrono::duration<double> elapsed = finish - start;

            // Calculate the number of particles per second
            double nParticlesPerSecond = nParticles / elapsed.count();
            time = elapsed.count() * 1000;
            part = nParticlesPerSecond;

            LOG4CPLUS_INFO(logger, "Processed " << nParticles << " in " << elapsed.count() << " seconds ("<< nParticlesPerSecond <<" particles/second).");
            LOG4CPLUS_INFO(logger, "Solver interval: start=" << std::setprecision(17) << intervalStart
                                                             << " end=" << intervalEnd << " seconds=" << elapsed.count());
        }
        // Keep the next forcing load outside the current solver interval on every rank.
#ifdef USE_MPI
        MPI_Barrier(MPI_COMM_WORLD);
#endif
#ifdef USE_EMPI
        MPI_Barrier(ADM_COMM_WORLD);
#endif
    }

    // Rank-0 output time: the writes themselves, or the snapshots and queueing with io.async
    auto outputStart = std::chrono::steady_clock::now();

    // Outputs written by every rank instead of rank 0 alone (validated at configuration load)
    bool collective=config->ParallelWrite()=="collective";
    string collectiveHistory, collectiveConcentration;
    double collectiveHistoryTime=0;

    // Check if this is the process with world_rank==0
    if (world_rank==0) {
        Calendar calFinal;

        // Output cadence origin: the start of the UTC hour containing simulation.start
        // (whole seconds). Equal to simulation.start for whole-hour starts; a start such as
        // 10:30 keeps outputs on the whole-hour forcing records instead of never matching.
        if (!std::isfinite(config->JulianStart()))
            throw std::runtime_error("simulation.start is required: it is the output cadence origin");
        long long startSecond=std::llround(config->JulianStart()*86400);
        double startOceanTime=(double)(startSecond-((startSecond%3600)+3600)%3600);

        // Calculate the oceanTime at the end of calculations
        double finalOceanTime=config->Backward() ? oceanModelAdapter->OceanTime()[0] :
                              oceanModelAdapter->OceanTime()[ocean_time-1];

        // Convert the ocean time from modified julian to gregorian calendar
        JulianDate::fromModJulian(finalOceanTime/86400, calFinal);

        // Check if the history must be saved
        if (!config->SaveHistory().empty()) {
        // Check if the history must be saved
            // Round to whole seconds: modified Julian days carry O(1e-5) s round-off
            if (std::llround(finalOceanTime-startOceanTime)%config->RestartInterval() == 0) {
                // Create the history filename
                string historyFilename = config->HistoryRoot() + calFinal.asNCEPdate() ;

                LOG4CPLUS_INFO(logger, "Saving restart:" << historyFilename);

                // Collective output: every rank writes after the rank-0 decision is broadcast
                if (collective) {
                    collectiveHistory=historyFilename;
                    collectiveHistoryTime=finalOceanTime;
                } else {
                // An asynchronous write gets a snapshot: the solver keeps updating the particles
                bool historyFormat=config->SaveHistory()=="text" || config->SaveHistory()=="json" ||
                                   config->SaveHistory()=="nc";
                std::shared_ptr<Particles> snapshot=outputWriter->options().async && historyFormat ?
                        std::make_shared<Particles>(*particles) : particles;
                std::shared_ptr<OceanModelAdapter> adapter=oceanModelAdapter;
                std::shared_ptr<Config> historyConfig=config;

                // Check if the history has to be saved as text (Fortran WaComM compatibility)
                if (config->SaveHistory() == "text") {

                    // Save the history as text
                    outputWriter->submit(historyFilename + ".txt", [snapshot](const string &path) {
                        snapshot->saveAsTxt(path);
                    }, false);

                    // Check if the history has to be saved as geojson - to be used only for a small amount of particles
                } else if (config->SaveHistory() == "json") {

                    // Save the history as geojson
                    outputWriter->submit(historyFilename + ".json", [snapshot, finalOceanTime, adapter](const string &path) {
                        snapshot->saveAsJson(path, finalOceanTime, adapter);
                    }, false);

                    // Check if the history has to be saved as NetCDF file (new style, suggested)
                } else if (config->SaveHistory() == "nc") {

                    // Save the history as NetCDF
                    outputWriter->submit(historyFilename + ".nc", [snapshot, finalOceanTime, adapter, historyConfig](const string &path) {
                        snapshot->saveAsNetCDF(path, finalOceanTime, adapter, historyConfig);
                    }, true);
                }
                }
            }
        }

        if (std::llround(finalOceanTime-startOceanTime)%config->TimeStep() == 0) {
            // Create the output filename
            string ncOutputFilename=config->NcOutputRoot()+cal.asNCEPdate()+".nc";

            LOG4CPLUS_INFO(logger, "Saving history:" << ncOutputFilename);

            // Save the history
            if (collective) {
                collectiveConcentration=ncOutputFilename;
            } else {
            std::shared_ptr<OceanModelAdapter> adapter=oceanModelAdapter;
            std::shared_ptr<Config> outputConfig=config;
            outputWriter->submit(ncOutputFilename, [concentration, adapter, outputConfig](const string &path) {
                save(path, *concentration, adapter, outputConfig);
            }, true);
            }
            //save(ncOutputFilename);
        }
    }

#ifdef WACOMM_PARALLEL_NETCDF
    // Collective output (docs/io.md#collective-writes): rank 0 decided the files and their names
    if (collective) {
        ParallelOutput::broadcast(MPI_COMM_WORLD, collectiveHistory);
        ParallelOutput::broadcast(MPI_COMM_WORLD, collectiveConcentration);
        MPI_Bcast(&collectiveHistoryTime, 1, MPI_DOUBLE, 0, MPI_COMM_WORLD);
        Particles *rootParticles=world_rank==0 ? particles.get() : nullptr;

        if (!collectiveHistory.empty() && config->SaveHistory() == "text") {
            ParallelOutput::writeTextHistory(MPI_COMM_WORLD, collectiveHistory + ".txt", rootParticles,
                                             config->Fsync(), config->MpiioHints());
        } else if (!collectiveHistory.empty() && config->SaveHistory() == "nc") {
            ParallelOutput::writeNetCDFHistory(MPI_COMM_WORLD, collectiveHistory + ".nc", rootParticles,
                                               collectiveHistoryTime, oceanModelAdapter, config,
                                               config->Fsync(), config->MpiioHints());
        }
        if (!collectiveConcentration.empty()) {
            std::shared_ptr<OceanModelAdapter> adapter=oceanModelAdapter;
            std::shared_ptr<Config> outputConfig=config;
            ParallelOutput::writeConcentration(MPI_COMM_WORLD, collectiveConcentration,
                                               world_rank==0 ? concentration.get() : nullptr, oceanModelAdapter,
                                               [concentration, adapter, outputConfig](const string &path) {
                                                   save(path, *concentration, adapter, outputConfig, false);
                                               }, config->Fsync(), config->MpiioHints());
        }
    }
#else
    (void)collectiveHistoryTime;
#endif
    if (world_rank==0) {
        std::chrono::duration<double> output = std::chrono::steady_clock::now() - outputStart;
        LOG4CPLUS_INFO(logger, "OUTPUT sec: " << output.count());
    }

#ifdef USE_EMPI
    ADM_RegisterSysAttributesDouble ("ADM_GLOBAL_TIME", &time);
    ADM_RegisterSysAttributesDouble ("ADM_GLOBAL_PARTICLES", &part);
    ADM_RegisterSysAttributesInt ("ADM_GLOBAL_ITERATION", &idx);

    int status;
    status = ADM_MalleableRegion(ADM_SERVICE_STOP);

    return status;
#endif

    return 0;
};

Wacomm::~Wacomm() = default;

#ifdef USE_CUDA
// Free every device array of one GPU; the caller selects the device
static void releaseDevice(WacommVariables &d) {
    for (void *p : {(void *)d.oceanTimeDevice, (void *)d.depthIntervalsDevice, (void *)d.lonRadDevice,
                    (void *)d.latRadDevice, (void *)d.maskDevice, (void *)d.hDevice, (void *)d.zetaDevice,
                    (void *)d.uDevice, (void *)d.vDevice, (void *)d.wDevice, (void *)d.aktDevice,
                    (void *)d.windU10Device, (void *)d.windV10Device, (void *)d.stokesUDevice,
                    (void *)d.stokesVDevice, (void *)d.configDevice}) {
        if (p) gpuErrchk(cudaFree(p));
    }
    d = WacommVariables{};
}
#endif

DeviceForcing::~DeviceForcing() {
#ifdef USE_CUDA
    for (size_t i=0; i<gpus.size() && i<devices.size(); i++) {
        if (cudaSetDevice(devices[i]) == cudaSuccess) releaseDevice(gpus[i]);
    }
#endif
}

double Wacomm::uploadForcing(int num_gpus) {
#ifdef USE_CUDA
    auto str = std::chrono::high_resolution_clock::now();
    DeviceForcing &device = *deviceForcing;

    size_t records = oceanModelAdapter->OceanTime().Nx();
    size_t eta = oceanModelAdapter->Mask().Nx(), xi = oceanModelAdapter->Mask().Ny();
    size_t sRho = oceanModelAdapter->SRho().Nx(), sW = oceanModelAdapter->SW().Nx();

    // Elements of one record of each time-dependent field; records are contiguous along the time axis
    size_t zetaRecord = eta * xi, rhoRecord = sRho * eta * xi, wRecord = sW * eta * xi;

    // A caller without an assignment, such as a component test, uses the first num_gpus devices
    if (device.devices.size() != (size_t) num_gpus) {
        device.devices = NumericalHelpers::deviceAssignment(num_gpus, 0, 1);
    }

    // Another grid or device count makes the resident arrays unusable
    if (device.gpus.size() != (size_t) num_gpus || device.eta != eta || device.xi != xi ||
        device.sRho != sRho || device.sW != sW) {
        for (size_t i = 0; i < device.gpus.size(); i++) {
            gpuErrchk(cudaSetDevice(device.devices[i]));
            releaseDevice(device.gpus[i]);
        }
        device.gpus.assign(num_gpus, WacommVariables{});
        device.capacity = 0;
        device.records = 0;
        device.eta = eta; device.xi = xi; device.sRho = sRho; device.sW = sW;
    }

    // This window's first record and the resident window's last record, both in the tracking direction
    bool backward = config->Backward();
    size_t first = backward ? records - 1 : 0;
    size_t last = backward ? 0 : device.records - 1;
    bool reuse = device.reuseBoundary && device.records >= 2 && records >= 2 &&
                 device.boundaryTime == oceanModelAdapter->OceanTime()(first);

    // Records uploaded from the host: all of them, or all but the reused one
    size_t uploadFirst = reuse && !backward ? 1 : 0;
    size_t uploadCount = reuse ? records - 1 : records;
    size_t capacity = std::max(device.capacity, records);

    /*
     * Each used GPU receives the same window. The copies are synchronous, so one host thread per device
     * lets the uploads to different GPUs proceed concurrently instead of one device after another; every
     * thread selects its own device and writes only its arrays.
     */
    auto uploadDevice = [&](int i) {
        gpuErrchk(cudaSetDevice(device.devices[i]));
        WacommVariables &d = device.gpus[i];

        // Static grid arrays and the configuration are allocated once per grid
        if (!d.lonRadDevice) {
            gpuErrchk(cudaMalloc((void**) &(d.lonRadDevice), zetaRecord * sizeof(double)));
            gpuErrchk(cudaMalloc((void**) &(d.latRadDevice), zetaRecord * sizeof(double)));
            gpuErrchk(cudaMalloc((void**) &(d.maskDevice), zetaRecord * sizeof(double)));
            gpuErrchk(cudaMalloc((void**) &(d.hDevice), zetaRecord * sizeof(double)));
            gpuErrchk(cudaMalloc((void**) &(d.configDevice), sizeof(struct config_data)));
        }

        // The time axis and depth intervals are small: reallocate them for every window
        if (d.oceanTimeDevice) gpuErrchk(cudaFree(d.oceanTimeDevice));
        if (d.depthIntervalsDevice) gpuErrchk(cudaFree(d.depthIntervalsDevice));
        gpuErrchk(cudaMalloc((void**) &(d.oceanTimeDevice), records * sizeof(double)));
        gpuErrchk(cudaMalloc((void**) &(d.depthIntervalsDevice), oceanModelAdapter->DepthIntervals().Nx() * sizeof(double)));

        float **fields[5] = {&d.zetaDevice, &d.uDevice, &d.vDevice, &d.wDevice, &d.aktDevice};
        size_t recordSize[5] = {zetaRecord, rhoRecord, rhoRecord, wRecord, wRecord};
        float *hostFields[5] = {oceanModelAdapter->Zeta(), oceanModelAdapter->U(), oceanModelAdapter->V(),
                                oceanModelAdapter->W(), oceanModelAdapter->AKT()};

        if (capacity > device.capacity) {
            // Grow the time-dependent fields, carrying the boundary record into the new arrays
            for (int f = 0; f < 5; f++) {
                float *grown = nullptr;
                gpuErrchk(cudaMalloc((void**) &grown, capacity * recordSize[f] * sizeof(float)));
                if (reuse) {
                    gpuErrchk(cudaMemcpy(grown + first * recordSize[f], *fields[f] + last * recordSize[f],
                                         recordSize[f] * sizeof(float), cudaMemcpyDeviceToDevice));
                }
                if (*fields[f]) gpuErrchk(cudaFree(*fields[f]));
                *fields[f] = grown;
            }
        } else if (reuse) {
            // Move the boundary record inside the arrays; with at least two records the slots never overlap
            for (int f = 0; f < 5; f++) {
                gpuErrchk(cudaMemcpy(*fields[f] + first * recordSize[f], *fields[f] + last * recordSize[f],
                                     recordSize[f] * sizeof(float), cudaMemcpyDeviceToDevice));
            }
        }

        // Weather and wave fields are uploaded whole, and reallocated with the window
        size_t windSize = weatherModelAdapter ? weatherModelAdapter->WindU10().Nx() * weatherModelAdapter->WindU10().Ny() * weatherModelAdapter->WindU10().Nz() : 0;
        size_t stokesSize = waveModelAdapter ? waveModelAdapter->StokesU().Nx() * waveModelAdapter->StokesU().Ny() * waveModelAdapter->StokesU().Nz() : 0;
        for (float **field : {&d.windU10Device, &d.windV10Device, &d.stokesUDevice, &d.stokesVDevice}) {
            if (*field) gpuErrchk(cudaFree(*field));
            *field = nullptr;
        }
        if (weatherModelAdapter) {
            gpuErrchk(cudaMalloc((void**) &(d.windU10Device), windSize * sizeof(float)));
            gpuErrchk(cudaMalloc((void**) &(d.windV10Device), windSize * sizeof(float)));
        }
        if (waveModelAdapter) {
            gpuErrchk(cudaMalloc((void**) &(d.stokesUDevice), stokesSize * sizeof(float)));
            gpuErrchk(cudaMalloc((void**) &(d.stokesVDevice), stokesSize * sizeof(float)));
        }

        //copy data from host to device
        gpuErrchk(cudaMemcpy(d.oceanTimeDevice, oceanModelAdapter->OceanTime(), records * sizeof(double), cudaMemcpyHostToDevice));
        gpuErrchk(cudaMemcpy(d.depthIntervalsDevice, oceanModelAdapter->DepthIntervals(), oceanModelAdapter->DepthIntervals().Nx() * sizeof(double), cudaMemcpyHostToDevice));
        gpuErrchk(cudaMemcpy(d.lonRadDevice, oceanModelAdapter->LonRad(), zetaRecord * sizeof(double), cudaMemcpyHostToDevice));
        gpuErrchk(cudaMemcpy(d.latRadDevice, oceanModelAdapter->LatRad(), zetaRecord * sizeof(double), cudaMemcpyHostToDevice));
        gpuErrchk(cudaMemcpy(d.maskDevice, oceanModelAdapter->Mask(), zetaRecord * sizeof(double), cudaMemcpyHostToDevice));
        gpuErrchk(cudaMemcpy(d.hDevice, oceanModelAdapter->H(), zetaRecord * sizeof(double), cudaMemcpyHostToDevice));
        gpuErrchk(cudaMemcpy(d.configDevice, config->dataptr(), sizeof(struct config_data), cudaMemcpyHostToDevice));
        for (int f = 0; f < 5; f++) {
            gpuErrchk(cudaMemcpy(*fields[f] + uploadFirst * recordSize[f], hostFields[f] + uploadFirst * recordSize[f],
                                 uploadCount * recordSize[f] * sizeof(float), cudaMemcpyHostToDevice));
        }
        if (weatherModelAdapter) {
            gpuErrchk(cudaMemcpy(d.windU10Device, weatherModelAdapter->WindU10(), windSize * sizeof(float), cudaMemcpyHostToDevice));
            gpuErrchk(cudaMemcpy(d.windV10Device, weatherModelAdapter->WindV10(), windSize * sizeof(float), cudaMemcpyHostToDevice));
        }
        if (waveModelAdapter) {
            gpuErrchk(cudaMemcpy(d.stokesUDevice, waveModelAdapter->StokesU(), stokesSize * sizeof(float), cudaMemcpyHostToDevice));
            gpuErrchk(cudaMemcpy(d.stokesVDevice, waveModelAdapter->StokesV(), stokesSize * sizeof(float), cudaMemcpyHostToDevice));
        }
    };
    if (num_gpus == 1) {
        uploadDevice(0);
    } else {
        /*
         * Copies from pageable memory are staged by the host CPU, so upload threads confined to fewer cores
         * than devices, as those of an MPI rank with one OpenMP thread or of the bound OpenMP master thread
         * are, upload one device after another. Page-locking the uploaded records of the time-dependent
         * fields for the duration of the upload lets every device read them by DMA. Registration costs a
         * pass over the records, so threads free to run on enough cores keep pageable copies. Registration
         * that fails, for example under a low locked-memory limit, leaves that field pageable; the uploaded
         * values are the same either way.
         */
        bool pin = true;
#ifdef __linux__
        cpu_set_t allowed;
        if (sched_getaffinity(0, sizeof(allowed), &allowed) == 0) pin = CPU_COUNT(&allowed) < num_gpus;
#endif
        float *hostFields[5] = {oceanModelAdapter->Zeta(), oceanModelAdapter->U(), oceanModelAdapter->V(),
                                oceanModelAdapter->W(), oceanModelAdapter->AKT()};
        size_t recordSize[5] = {zetaRecord, rhoRecord, rhoRecord, wRecord, wRecord};
        bool registered[5] = {false, false, false, false, false};
        for (int f = 0; f < 5 && pin; f++) {
            registered[f] = cudaHostRegister(hostFields[f] + uploadFirst * recordSize[f],
                                             uploadCount * recordSize[f] * sizeof(float),
                                             cudaHostRegisterPortable) == cudaSuccess;
            if (!registered[f]) cudaGetLastError();
        }
        std::vector<std::thread> uploads;
        for (int i = 0; i < num_gpus; i++) uploads.emplace_back(uploadDevice, i);
        for (auto &upload : uploads) upload.join();
        for (int f = 0; f < 5; f++) {
            if (registered[f]) gpuErrchk(cudaHostUnregister(hostFields[f] + uploadFirst * recordSize[f]));
        }
    }

    // Record the resident window and its boundary record for the next window
    device.capacity = capacity;
    device.records = records;
    device.boundaryTime = oceanModelAdapter->OceanTime()(backward ? 0 : records - 1);
    device.reuseBoundary = reuse;

    auto stp = std::chrono::high_resolution_clock::now();
    std::chrono::duration<double> elap = stp - str;
    return elap.count();
#else
    return 0;
#endif
}

void Wacomm::save(const string &fileName, Array4<float> &conc,
                  std::shared_ptr<OceanModelAdapter> oceanModelAdapter, std::shared_ptr<Config> config,
                  bool writeConcentration) {

    log4cplus::Logger logger = log4cplus::Logger::getInstance(LOG4CPLUS_TEXT("WaComM"));

    size_t ocean_time=oceanModelAdapter->OceanTime().Nx();
    size_t s_rho=oceanModelAdapter->SRho().Nx();
    size_t eta_rho=oceanModelAdapter->Mask().Nx();
    size_t xi_rho=oceanModelAdapter->Mask().Ny();



    LOG4CPLUS_INFO(logger,"Saving in: " << fileName);

    // Open the file for read access
    netCDF::NcFile dataFile(fileName, netCDF::NcFile::replace,NcFile::nc4);
    LOG4CPLUS_INFO(logger,"--------------: " << fileName);
    Provenance::writeBuildMetadata(dataFile,*config);

    NcDim oceanTimeDim = dataFile.addDim("ocean_time", ocean_time);
    NcVar oceanTimeVar = dataFile.addVar("ocean_time", ncDouble, oceanTimeDim);
    oceanTimeVar.putAtt("long_name","time since initialization");
    oceanTimeVar.putAtt("units","seconds since 1968-05-23 00:00:00 GMT");
    oceanTimeVar.putAtt("calendar","gregorian");
    oceanTimeVar.putAtt("field","time, scalar, series");
    oceanTimeVar.putAtt("_CoordinateAxisType","Time");
    oceanTimeVar.putVar(oceanModelAdapter->OceanTime()());

    NcDim sRhoDim = dataFile.addDim("s_rho", s_rho);
    NcVar sRhoVar = dataFile.addVar("s_rho", ncDouble, sRhoDim);
    sRhoVar.putAtt("long_name","S-coordinate at RHO-points");
    sRhoVar.putAtt("positive","up");
    sRhoVar.putAtt("standard_name","ocean_sigma_coordinates");
    sRhoVar.putAtt("field","s_rho, scalar");
    sRhoVar.putAtt("_CoordinateTransformType","Vertical");
    sRhoVar.putAtt("_CoordinateAxes","s_rho");
    sRhoVar.putAtt("_CoordinateAxisType","GeoZ");
    sRhoVar.putAtt("_CoordinateZisPositive","up");
    sRhoVar.putVar(oceanModelAdapter->SRho()());

    NcDim etaRhoDim = dataFile.addDim("eta_rho", eta_rho);
    NcDim xiRhoDim = dataFile.addDim("eta_xi", xi_rho);
    vector<NcDim> etaRhoXiRhoDims;
    etaRhoXiRhoDims.push_back(etaRhoDim);
    etaRhoXiRhoDims.push_back(xiRhoDim);
    NcVar latRhoVar = dataFile.addVar("lat_rho", ncDouble, etaRhoXiRhoDims);
    latRhoVar.putAtt("long_name","latitude of rho-points");
    latRhoVar.putAtt("unit","degree_north");
    latRhoVar.putAtt("standard_name","latitude");
    latRhoVar.putAtt("field","lat_rho, scalar");
    latRhoVar.putAtt("_coordinateaxistype","lat");
    latRhoVar.putVar(oceanModelAdapter->Lat()());

    NcVar lonRhoVar = dataFile.addVar("lon_rho", ncDouble, etaRhoXiRhoDims);
    lonRhoVar.putAtt("long_name","longitude of rho-points");
    lonRhoVar.putAtt("unit","degree_east");
    lonRhoVar.putAtt("standard_name","longitude");
    lonRhoVar.putAtt("field","lon_rho, scalar");
    lonRhoVar.putAtt("_coordinateaxistype","lon");
    lonRhoVar.putVar(oceanModelAdapter->Lon()());

    NcVar maskRhoVar = dataFile.addVar("mask_rho", ncDouble, etaRhoXiRhoDims);
    maskRhoVar.putAtt("long_name","mask on RHO-points");
    maskRhoVar.putAtt("coordinates","lon_rho lat_rho");
    maskRhoVar.putAtt("units","1");
    maskRhoVar.putVar(oceanModelAdapter->Mask()());

    NcVar hVar = dataFile.addVar("h", ncDouble, etaRhoXiRhoDims);
    hVar.putAtt("long_name","bathymetry at RHO-point");
    hVar.putAtt("units","meter");
    hVar.putAtt("coordinates","lon_rho lat_rho");
    hVar.putAtt("field","bath, scalar");
    hVar.putVar(oceanModelAdapter->H()());

    vector<NcDim> oceanTimeEtaRhoXiRhoDims;
    oceanTimeEtaRhoXiRhoDims.push_back(oceanTimeDim);
    oceanTimeEtaRhoXiRhoDims.push_back(etaRhoDim);
    oceanTimeEtaRhoXiRhoDims.push_back(xiRhoDim);

    NcVar hZeta = dataFile.addVar("zeta", ncFloat, oceanTimeEtaRhoXiRhoDims);
    hZeta.putAtt("long_name","free-surface");
    hZeta.putAtt("units","meter");
    hZeta.putAtt("time","ocean_time");
    hZeta.putAtt("coordinates","lon_rho lat_rho ocean_time");
    hZeta.putAtt("field","free-surface, scalar, series");
    hZeta.putAtt("_FillValue",ncFloat, 9.99999993e+36);
    hZeta.putVar(oceanModelAdapter->Zeta()());


    vector<NcDim> oceanTimeSRhoEtaRhoXiRhoDims;
    oceanTimeSRhoEtaRhoXiRhoDims.push_back(oceanTimeDim);
    oceanTimeSRhoEtaRhoXiRhoDims.push_back(sRhoDim);
    oceanTimeSRhoEtaRhoXiRhoDims.push_back(etaRhoDim);
    oceanTimeSRhoEtaRhoXiRhoDims.push_back(xiRhoDim);

    NcVar concVar = dataFile.addVar("conc", ncFloat, oceanTimeSRhoEtaRhoXiRhoDims);
    concVar.putAtt("long_name","concentration_of_suspended_matter_in_sea_water");
    concVar.putAtt("units","1");
    concVar.putAtt("coordinates","lon_rho lat_rho s_rho ocean_time");
    concVar.putAtt("field","");
    concVar.putAtt("time","ocean_time");
    concVar.putAtt("_FillValue",ncFloat, 9.99999993e+36);

    // Collective output defines the variable here and writes it from every rank
    if (writeConcentration) concVar.putVar(conc());

}
/*
void Wacomm::save(const string &fileName)
{
    size_t ocean_time=oceanModelAdapter->OceanTime().Nx();
    Array4<float> conc(ocean_time,
                       oceanModelAdapter->Depth().Nx(),
                       oceanModelAdapter->Latitude().Nx(),
                       oceanModelAdapter->Longitude().Nx());

    for (int k=0; k<oceanModelAdapter->Depth().Nx(); k++) {
        for (int j=0; k<oceanModelAdapter->Latitude().Nx(); j++) {
            for (int i=0; k<oceanModelAdapter->Longitude().Nx(); i++) {
                conc(0,k,j,i)=0;
            }
        }
    }

    LOG4CPLUS_INFO(logger,"Preparing NetCDF...");

    double maxDepth=oceanModelAdapter->Depth()[0];
    double minDepth=oceanModelAdapter->Depth()[oceanModelAdapter->Depth().Nx()-1];
    double minLat=oceanModelAdapter->Latitude()[0];
    double maxLat=oceanModelAdapter->Latitude()[oceanModelAdapter->Latitude().Nx()-1];
    double minLon=oceanModelAdapter->Longitude()[0];
    double maxLon=oceanModelAdapter->Longitude()[oceanModelAdapter->Longitude().Nx()-1];

    // Get the number of particles
    size_t nParticles = particles->size();

    // For each particle...
    for (int idx = 0; idx < nParticles; idx++) {
        // Get the reference to the particle
        const Particle &particle = particles->at(idx);


        if (particle.J() < 0 || particle.I() < 0 || particle.K() > 0) {
            continue;
        }


        double depth, latitude, longitude;
        oceanModelAdapter->kji2deplatlon(particle.K(), particle.J(), particle.I(), depth, latitude, longitude);

        if (depth == 1e37 || latitude == 1e37 || longitude == 1e37) {
            continue;
        }

        double concK=oceanModelAdapter->Depth().Nx()*depth/(maxDepth-minDepth);
        double concJ=oceanModelAdapter->Latitude().Nx()*latitude/(maxLat-minLat);
        double concI=oceanModelAdapter->Longitude().Nx()*longitude/(maxLon-minLon);

        conc(ocean_time,concK,concJ,concI )++;
    }


    LOG4CPLUS_INFO(logger,"Saving NetCDF in: " << fileName);

    // Open the file for read access
    netCDF::NcFile dataFile(fileName, NcFile::write,NcFile::nc4);

    NcDim oceanTimeDim = dataFile.addDim("ocean_time", ocean_time);
    NcVar oceanTimeVar = dataFile.addVar("ocean_time", ncDouble, oceanTimeDim);
    oceanTimeVar.putAtt("long_name","time since initialization");
    oceanTimeVar.putAtt("units","seconds since 1968-05-23 00:00:00 GMT");
    oceanTimeVar.putAtt("calendar","gregorian");
    oceanTimeVar.putAtt("field","time, scalar, series");
    oceanTimeVar.putAtt("_CoordinateAxisType","Time");
    oceanTimeVar.putVar(oceanModelAdapter->OceanTime()());

    NcDim latitudeDim = dataFile.addDim("latitude", oceanModelAdapter->Latitude().Nx());
    NcVar laitudeVar = dataFile.addVar("latitude", ncDouble, latitudeDim);
    laitudeVar.putAtt("long_name","latitude o");
    laitudeVar.putAtt("unit","degree_north");
    laitudeVar.putAtt("standard_name","latitude");
    laitudeVar.putAtt("field","latitude, scalar");
    laitudeVar.putAtt("_coordinateaxistype","lat");
    laitudeVar.putVar(oceanModelAdapter->Latitude()());

    NcDim longitudeDim = dataFile.addDim("longitude", oceanModelAdapter->Longitude().Nx());
    NcVar longitudeVar = dataFile.addVar("longitude", ncDouble, longitudeDim);
    longitudeVar.putAtt("long_name","longitude o");
    longitudeVar.putAtt("unit","degree_north");
    longitudeVar.putAtt("standard_name","longitude");
    longitudeVar.putAtt("field","latitude, scalar");
    longitudeVar.putAtt("_coordinateaxistype","lon");
    longitudeVar.putVar(oceanModelAdapter->Longitude()());

    vector<NcDim> oceanTimeDepthLatitudeLongitudeDims;
    oceanTimeDepthLatitudeLongitudeDims.push_back(oceanTimeDim);
    oceanTimeDepthLatitudeLongitudeDims.push_back(depthDim);
    oceanTimeDepthLatitudeLongitudeDims.push_back(latitudeDim);
    oceanTimeDepthLatitudeLongitudeDims.push_back(longitudeDim);

    NcVar concVar = dataFile.addVar("conc", ncFloat, oceanTimeDepthLatitudeLongitudeDims);
    concVar.putAtt("long_name","concentration_of_suspended_matter_in_sea_water");
    concVar.putAtt("units","1");
    concVar.putAtt("coordinates","longitude latitude depth ocean_time");
    concVar.putAtt("field","");
    concVar.putAtt("time","ocean_time");
    concVar.putAtt("_FillValue",ncFloat, 9.99999993e+36);
    concVar.putVar(conc());

}
*/
