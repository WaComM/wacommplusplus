//
// Created by Raffaele Montella on 14/12/20.
//

#include "WacommPlusPlus.hpp"
#include "JulianDate.hpp"
#include "OceanModelAdapterFactory.hpp"
#include "WeatherModelAdapterFactory.hpp"
#include "WaveModelAdapterFactory.hpp"
#include "ResourceLimits.hpp"
#include "ForcingPrefetch.hpp"
#include "NetcdfLock.hpp"
#include "NumericalHelpers.hpp"
#include <algorithm>
#include <chrono>
#include <stdexcept>
#include <unordered_map>
#include <vector>

#ifdef USE_OMP
#include <omp.h>
#ifdef __linux__
#include <pthread.h>
#include <sched.h>
#endif
#endif

#if defined(USE_MPI) || defined(USE_EMPI)
#define OMPI_SKIP_MPICXX
#include <mpi.h>
#endif

#ifdef USE_CUDA
#include <cuda_runtime_api.h>
#endif

#ifdef USE_EMPI
extern "C" {
#include <empi.h>
}
#endif

WacommPlusPlus::~WacommPlusPlus() = default;

namespace {
#if defined(USE_OMP) && defined(__linux__)
// With OMP_PROC_BIND, a thread started by the solver's master thread inherits its single core.
// Allow the calling thread every processor of the OpenMP places instead, so that the scheduler
// can move it to a core no solver thread uses. Without places, the affinity is left unchanged.
void allowOpenMPPlaces() {
    int places=omp_get_num_places();
    if (places<=0) return;
    cpu_set_t cpus;
    CPU_ZERO(&cpus);
    for (int place=0; place<places; place++) {
        std::vector<int> ids(omp_get_place_num_procs(place));
        omp_get_place_proc_ids(place, ids.data());
        for (int id: ids) if (id>=0 && id<CPU_SETSIZE) CPU_SET(id, &cpus);
    }
    if (CPU_COUNT(&cpus)>0) pthread_setaffinity_np(pthread_self(), sizeof(cpus), &cpus);
}
#endif

// Compare the estimated forcing of the ranks on each node with the node memory limit before
// any field is read (docs/parallelism.md#resource-limits)
void checkForcingMemory(const std::shared_ptr<Config> &config, log4cplus::Logger &logger, int world_rank,
                        int inputFirst, int inputDirection) {
    if (config->MemoryCheck()=="off") return;

    // World rank 0 reads the header of the first window in the tracking direction
    std::uint64_t rankBytes=0;
    if (world_rank==0) {
        try {
            int adjacentIdx=inputFirst+inputDirection;
            bool adjacent=adjacentIdx>=0 && adjacentIdx<(int)config->NcInputs().size();
            NetcdfLock::Priority netcdfLock(OutputWriter::netcdfMutex());
            auto adapter=OceanModelAdapterFactory::create(config->OceanModel(),config->NcInputs()[inputFirst]);
            // io.prefetch holds a third window when the run has one to read ahead
            bool prefetch=config->PrefetchForcing() && config->NcInputs().size()>2;
            rankBytes=ResourceLimits::residentForcingBytes(adapter->dimensions(),adjacent,prefetch);
        } catch (const std::exception &e) {
            // The adapter reports an unreadable input with its own validation message
            LOG4CPLUS_DEBUG(logger, "Forcing memory estimate unavailable: " << e.what());
        }
    }

    int nodeRanks=1, nodeRank=0;
#if defined(USE_MPI) || defined(USE_EMPI)
#ifdef USE_EMPI
    MPI_Comm comm=ADM_COMM_WORLD;
#else
    MPI_Comm comm=MPI_COMM_WORLD;
#endif
    MPI_Bcast(&rankBytes,1,MPI_UINT64_T,0,comm);
    MPI_Comm node;
    MPI_Comm_split_type(comm,MPI_COMM_TYPE_SHARED,0,MPI_INFO_NULL,&node);
    MPI_Comm_size(node,&nodeRanks);
    MPI_Comm_rank(node,&nodeRank);
    MPI_Comm_free(&node);
#endif

    // The first rank of each node compares its node demand with the limit it sees
    int verdict=(int)ResourceLimits::MemoryVerdict::Unknown;
    if (nodeRank==0 && rankBytes>0) {
        std::uint64_t demand=rankBytes*(std::uint64_t)nodeRanks;
        ResourceLimits::MemoryLimit limit=ResourceLimits::processMemoryLimit();
        verdict=(int)ResourceLimits::assess(demand,limit);
        std::string estimate="Estimated forcing memory on the node of world rank " + std::to_string(world_rank) + ": " +
                             std::to_string(nodeRanks) + " rank(s) x " + ResourceLimits::gib(rankBytes) + " = " +
                             ResourceLimits::gib(demand);
        if (!limit.known()) {
            LOG4CPLUS_INFO(logger, estimate << "; no memory limit is visible");
        } else {
            estimate+=" against " + ResourceLimits::gib(limit.bytes) + " (" + limit.source + ")";
            if (verdict==(int)ResourceLimits::MemoryVerdict::Exceeds && config->MemoryCheck()=="error") {
                LOG4CPLUS_ERROR(logger, estimate << "; the run would exceed the limit. Use fewer ranks per node, "
                                                 << "OpenMP threads, or more memory (Slurm --mem), "
                                                 << "or set simulation.memory_check to warn or off");
            } else if (verdict>=(int)ResourceLimits::MemoryVerdict::Warn) {
                LOG4CPLUS_WARN(logger, estimate << "; above 80% of the limit");
            } else {
                LOG4CPLUS_INFO(logger, estimate);
            }
        }
    }

#if defined(USE_MPI) || defined(USE_EMPI)
    MPI_Allreduce(MPI_IN_PLACE,&verdict,1,MPI_INT,MPI_MAX,comm);
#endif
    if (verdict==(int)ResourceLimits::MemoryVerdict::Exceeds && config->MemoryCheck()=="error") {
        throw std::runtime_error("estimated forcing memory exceeds the node memory limit (simulation.memory_check=error)");
    }
}
}

WacommPlusPlus::WacommPlusPlus(std::shared_ptr<Config> config): config(config) {
    logger = log4cplus::Logger::getInstance(LOG4CPLUS_TEXT("WaComM"));

    // Create the particles
    particles = std::make_shared<Particles>();

    // Create the sources
    sources =  std::make_shared<Sources>();
}



void WacommPlusPlus::run() {
    LOG4CPLUS_DEBUG(logger, "External loop...");

    // Rank-0 time of the whole run, from configuration to the last published output
    auto runStart=std::chrono::steady_clock::now();

    int world_size = 1, world_rank = 0;
    char mpi_name[128];
    int len, nParticles = 0;

    char bin[1024];
    snprintf(bin,sizeof(bin),"%s","wacomm");

    int idx = 0;
    double p = 17000, t = 0.0;
    double time_average = 0.0;
    double part_average = 0.0;
    double cuda_average = 0.0;

#ifdef USE_MPI
    MPI_Comm_size(MPI_COMM_WORLD, &world_size);
    MPI_Comm_rank(MPI_COMM_WORLD, &world_rank);
#endif

#ifdef USE_EMPI
    MPI_Comm_size(ADM_COMM_WORLD, &world_size);
    MPI_Comm_rank(ADM_COMM_WORLD, &world_rank);

    MPI_Get_processor_name (mpi_name, &len);
    
    if (world_rank == 0) {
        nParticles = -1;
    }

    // get process type
    int proctype;
    ADM_GetSysAttributesInt ("ADM_GLOBAL_PROCESS_TYPE", &proctype);

    // if process is native
    if (proctype == ADM_NATIVE) {
        printf ("Rank(%d/%d): Process native\n", world_rank, world_size);
    // if process is spawned
    } else {
        printf ("Rank(%d/%d): Process spawned\n", world_rank, world_size);
    }

    ADM_GetSysAttributesInt ("ADM_GLOBAL_ITERATION", &idx);
    ADM_RegisterSysAttributesDouble ("ADM_GLOBAL_PARTICLES", &p);
    ADM_RegisterSysAttributesDouble ("ADM_GLOBAL_TIME", &t);

    /* starting monitoring service */
    ADM_MonitoringService (ADM_SERVICE_START);
#endif

    int inputDirection=config->Backward() ? -1 : 1;
    int inputFirst=config->Backward() ? (int)config->NcInputs().size()-1 : 0;
    // Output publication, synchronous or asynchronous (docs/io.md); only rank 0 writes
    std::shared_ptr<OutputWriter> outputWriter;
    if (world_rank == 0) {
        outputWriter = std::make_shared<OutputWriter>(*config);
    }

    // Fail before reading forcing that cannot fit in the node memory
    if (!config->NcInputs().empty()) {
        checkForcingMemory(config,logger,world_rank,inputFirst,inputDirection);
    }

    std::unordered_map<int,std::shared_ptr<OceanModelAdapter>> oceanWindows;
    std::unordered_map<int,std::shared_ptr<WeatherModelAdapter>> weatherWindows;
    std::unordered_map<int,std::shared_ptr<WaveModelAdapter>> waveWindows;
    // Rank-0 parts of the forcing preparation of one window: waiting for the NetCDF lock, ocean reads,
    // the rest of the ocean processing (normalization), and the appended boundary records; the remainder
    // is weather and wave processing and regridding
    double forcingWait=0, forcingRead=0, forcingNormalize=0, forcingBoundary=0;
    auto secondsSince=[](std::chrono::steady_clock::time_point start) {
        std::chrono::duration<double> elapsed=std::chrono::steady_clock::now()-start;
        return elapsed.count();
    };

    // A window read ahead on the prefetch thread (io.prefetch, docs/parallelism.md#forcing-prefetch)
    struct PrefetchedWindow {
        std::shared_ptr<OceanModelAdapter> ocean;
        std::shared_ptr<WeatherModelAdapter> weather;
        std::shared_ptr<WaveModelAdapter> wave;
        double seconds=0;
    };
    ForcingPrefetch<PrefetchedWindow> prefetch;

    // Rank-0 wait for a prefetched window, and the prefetch thread's preparation time of the windows taken
    double forcingPrefetchWait=0, forcingBackground=0;

    // Read every forcing of one window on the prefetch thread, holding the NetCDF lock as the solver thread does
    std::shared_ptr<Config> prefetchConfig=config;
    auto readWindow=[prefetchConfig](int index) {
#ifdef USE_OMP
        // The solver threads keep the cores: the adapters process on this thread only
        omp_set_num_threads(1);
#ifdef __linux__
        allowOpenMPPlaces();
#endif
#endif
        PrefetchedWindow window;
        // Give the lock up between ocean variable reads to the solver thread and the output writer
        NetcdfLock::Yielding netcdfLock(OutputWriter::netcdfMutex());
        auto start=std::chrono::steady_clock::now();
        string ocean=prefetchConfig->NcInputs()[index];
        window.ocean=OceanModelAdapterFactory::create(prefetchConfig->OceanModel(),ocean);
        window.ocean->process();
        if (prefetchConfig->WeatherModel()=="WRF") {
            string weather=prefetchConfig->WeatherInputs()[index];
            window.weather=WeatherModelAdapterFactory::create(prefetchConfig->WeatherModel(),weather,prefetchConfig->WeatherSourceCrs());
            window.weather->process();
        }
        if (prefetchConfig->WaveModel()=="WW3") {
            string wave=prefetchConfig->WaveInputs()[index];
            window.wave=WaveModelAdapterFactory::create(prefetchConfig->WaveModel(),wave,prefetchConfig->WaveSourceCrs());
            window.wave->process();
        }
        std::chrono::duration<double> elapsed=std::chrono::steady_clock::now()-start;
        window.seconds=elapsed.count();
        return window;
    };

    // Move a prefetched window into the window maps when the run needs it
    auto takePrefetched=[&](int index) {
        if (!prefetch.holds(index)) return;
        auto waitStart=std::chrono::steady_clock::now();
        PrefetchedWindow window=prefetch.take();
        forcingPrefetchWait+=secondsSince(waitStart);
        forcingBackground+=window.seconds;
        oceanWindows[index]=window.ocean;
        if (window.weather) weatherWindows[index]=window.weather;
        if (window.wave) waveWindows[index]=window.wave;
    };

    auto oceanWindow=[&](int index) {
        takePrefetched(index);
        auto found=oceanWindows.find(index);
        if (found!=oceanWindows.end()) return found->second;
        string& input=config->NcInputs()[index];
        // NetCDF is not thread safe: exclude the asynchronous output writer
        auto waitStart=std::chrono::steady_clock::now();
        NetcdfLock::Priority netcdfLock(OutputWriter::netcdfMutex());
        forcingWait+=secondsSince(waitStart);
        auto processStart=std::chrono::steady_clock::now();
        auto adapter=OceanModelAdapterFactory::create(config->OceanModel(),input);
        adapter->process(); oceanWindows[index]=adapter;
        double processSeconds=secondsSince(processStart);
        forcingRead+=adapter->ReadSeconds(); forcingNormalize+=processSeconds-adapter->ReadSeconds();
        return adapter;
    };
    auto weatherWindow=[&](int index) {
        takePrefetched(index);
        auto found=weatherWindows.find(index);
        if (found!=weatherWindows.end()) return found->second;
        string& input=config->WeatherInputs()[index];
        // NetCDF is not thread safe: exclude the asynchronous output writer
        auto waitStart=std::chrono::steady_clock::now();
        NetcdfLock::Priority netcdfLock(OutputWriter::netcdfMutex());
        forcingWait+=secondsSince(waitStart);
        auto adapter=WeatherModelAdapterFactory::create(config->WeatherModel(),input,config->WeatherSourceCrs());
        adapter->process(); weatherWindows[index]=adapter; return adapter;
    };
    auto waveWindow=[&](int index) {
        takePrefetched(index);
        auto found=waveWindows.find(index);
        if (found!=waveWindows.end()) return found->second;
        string& input=config->WaveInputs()[index];
        // NetCDF is not thread safe: exclude the asynchronous output writer
        auto waitStart=std::chrono::steady_clock::now();
        NetcdfLock::Priority netcdfLock(OutputWriter::netcdfMutex());
        forcingWait+=secondsSince(waitStart);
        auto adapter=WaveModelAdapterFactory::create(config->WaveModel(),input,config->WaveSourceCrs());
        adapter->process(); waveWindows[index]=adapter; return adapter;
    };
    // Forcing resident on the GPUs across windows (CUDA builds only)
    auto deviceForcing=std::make_shared<DeviceForcing>();
#ifdef USE_CUDA
    {
        /*
         * Each process uses its own share of the GPUs it sees: the ranks of one node take the visible
         * devices round-robin by node-local rank (docs/parallelism.md#gpu-assignment). Every rank used
         * to upload its forcing to, and launch on, all visible devices. The particle update depends only
         * on the particle state and identity-keyed random numbers, so the assignment does not change it.
         */
        int visible=0;
        if (cudaGetDeviceCount(&visible)!=cudaSuccess) visible=0;
        int localRank=0, localRanks=1;
#if defined(USE_MPI) && !defined(USE_EMPI)
        MPI_Comm nodeComm;
        MPI_Comm_split_type(MPI_COMM_WORLD, MPI_COMM_TYPE_SHARED, world_rank, MPI_INFO_NULL, &nodeComm);
        MPI_Comm_rank(nodeComm, &localRank);
        MPI_Comm_size(nodeComm, &localRanks);
        MPI_Comm_free(&nodeComm);
#endif
        deviceForcing->devices=NumericalHelpers::deviceAssignment(visible, localRank, localRanks);
        if (world_rank==0 && visible>0) {
            std::string list;
            for (int device : deviceForcing->devices) list+=(list.empty() ? "" : ",")+std::to_string(device);
            LOG4CPLUS_INFO(logger, "CUDA device assignment: rank 0 of " << localRanks << " on its node uses device(s) "
                                   << list << " of " << visible << " visible");
        }
    }
#endif

    for (int inputIdx=inputFirst;inputIdx>=0 && inputIdx<config->NcInputs().size();inputIdx+=inputDirection) {
        string &ncInput=config->NcInputs()[inputIdx];

        if (world_rank == 0) {
            LOG4CPLUS_INFO(logger, world_rank << ": Input from Ocean Model: " << ncInput);
        }

        // Forcing preparation: reading, normalization, boundary record, and regridding
        auto forcingStart=std::chrono::steady_clock::now();
        forcingWait=0; forcingRead=0; forcingNormalize=0; forcingBoundary=0; forcingPrefetchWait=0; forcingBackground=0;

        shared_ptr<OceanModelAdapter> oceanModelAdapter=oceanWindow(inputIdx);

        shared_ptr<WeatherModelAdapter> weatherModelAdapter;
        if (config->WeatherModel()=="WRF") {
            weatherModelAdapter=weatherWindow(inputIdx);
        }
        shared_ptr<WaveModelAdapter> waveModelAdapter;
        if (config->WaveModel()=="WW3") {
            waveModelAdapter=waveWindow(inputIdx);
        }

        // The previous window's boundary record came from this window or was verified bit-identical to it
        deviceForcing->reuseBoundary=deviceForcing->boundaryInput==inputIdx;
        deviceForcing->boundaryInput=-1;

        int adjacentIdx=inputIdx+inputDirection;
        if (adjacentIdx>=0 && adjacentIdx<config->NcInputs().size()) {
            shared_ptr<OceanModelAdapter> adjacentAdapter=oceanWindow(adjacentIdx);
            int boundaryRecord=config->Backward() ? (int)adjacentAdapter->OceanTime().Nx()-1 : 0;
            auto boundaryStart=std::chrono::steady_clock::now();
            oceanModelAdapter->appendBoundaryRecord(*adjacentAdapter,boundaryRecord,config->Backward());
            forcingBoundary+=secondsSince(boundaryStart);
            deviceForcing->boundaryInput=adjacentIdx;
            if (weatherModelAdapter) {
                auto adjacentWeather=weatherWindow(adjacentIdx);
                int weatherRecord=config->Backward() ? (int)adjacentWeather->Time().Nx()-1 : 0;
                auto boundaryStart=std::chrono::steady_clock::now();
                weatherModelAdapter->appendBoundaryRecord(*adjacentWeather,weatherRecord,config->Backward());
                forcingBoundary+=secondsSince(boundaryStart);
            }
            if (waveModelAdapter) {
                auto adjacentWave=waveWindow(adjacentIdx);
                int waveRecord=config->Backward() ? (int)adjacentWave->Time().Nx()-1 : 0;
                auto boundaryStart=std::chrono::steady_clock::now();
                waveModelAdapter->appendBoundaryRecord(*adjacentWave,waveRecord,config->Backward());
                forcingBoundary+=secondsSince(boundaryStart);
            }
        }
        if (weatherModelAdapter && config->WeatherRegridding()=="bilinear_geographic")
            weatherModelAdapter->regridBilinearGeographic(oceanModelAdapter->Lon(),oceanModelAdapter->Lat());
        else if (weatherModelAdapter && config->WeatherRegridding()=="bilinear_curvilinear_geographic")
            weatherModelAdapter->regridBilinearCurvilinearGeographic(oceanModelAdapter->Lon(),oceanModelAdapter->Lat());
        else if (weatherModelAdapter && config->WeatherRegridding()=="bilinear_projected")
            weatherModelAdapter->regridBilinearProjected(oceanModelAdapter->Lon(),oceanModelAdapter->Lat(),config->WeatherSourceCrs());
        if (waveModelAdapter && config->WaveRegridding()=="bilinear_geographic")
            waveModelAdapter->regridBilinearGeographic(oceanModelAdapter->Lon(),oceanModelAdapter->Lat());
        else if (waveModelAdapter && config->WaveRegridding()=="bilinear_curvilinear_geographic")
            waveModelAdapter->regridBilinearCurvilinearGeographic(oceanModelAdapter->Lon(),oceanModelAdapter->Lat());
        else if (waveModelAdapter && config->WaveRegridding()=="bilinear_projected")
            waveModelAdapter->regridBilinearProjected(oceanModelAdapter->Lon(),oceanModelAdapter->Lat(),config->WaveSourceCrs());

        // Log the rank-0 preparation time and the slowest rank's, which the solver interval waits for
        std::chrono::duration<double> forcing=std::chrono::steady_clock::now()-forcingStart;
        double forcingSeconds=forcing.count(), forcingMax=forcingSeconds;
#ifdef USE_MPI
        MPI_Reduce(&forcingSeconds, &forcingMax, 1, MPI_DOUBLE, MPI_MAX, 0, MPI_COMM_WORLD);
#endif
#ifdef USE_EMPI
        MPI_Reduce(&forcingSeconds, &forcingMax, 1, MPI_DOUBLE, MPI_MAX, 0, ADM_COMM_WORLD);
#endif
        if (world_rank == 0) {
            LOG4CPLUS_INFO(logger, "FORCING sec: " << forcingSeconds << " max: " << forcingMax
                                   << " wait: " << forcingWait << " read: " << forcingRead
                                   << " normalize: " << forcingNormalize << " boundary: " << forcingBoundary
                                   << " prefetch: " << forcingPrefetchWait << " background: " << forcingBackground);
        }

        // Rank-0 setup: sources, saved input, and restart
        auto setupStart=std::chrono::steady_clock::now();

        Calendar cal;

        // Time in "seconds since 1968-05-23 00:00:00"
        double modJulian=oceanModelAdapter->OceanTime()(0);

        // Convert time in days based
        modJulian=modJulian/86400;

        JulianDate::fromModJulian(modJulian, cal);

        // Check if the rank is 0
        if (world_rank == 0) {

            // Check if it is needed to load the sources
            if (config->UseSources() && sources->empty()) {
                string fileName = config->SourcesFile();
                if (fileName.empty()) {
                    sources->loadFromNamelist(config->ConfigFile());
                } else {
                    if (fileName.substr(fileName.find_last_of('.') + 1) == "json") {
                        // The configuration is a json
                        sources->loadFromJson(fileName, oceanModelAdapter);
                    } else {
                        // the configuration is a fortran style namelist
                        sources->loadFromNamelist(fileName);
                    }
                }
            }

            // Check if the processed input must be saved
            if (config->SaveInput()) {

                // Create the filename
                string inputFilename = config->NcInputRoot() + cal.asNCEPdate() + ".nc";

                // Show a information message
                LOG4CPLUS_INFO(logger,  "Saving processed output: " << inputFilename);

                // Save the processed input
                NetcdfLock::Priority netcdfLock(OutputWriter::netcdfMutex());
                oceanModelAdapter->saveAsNetCDF(inputFilename);
            }

            // Check if using the restart file (only if it is the first iteration)
            if (idx==0 && config->UseRestart() && !config->RestartFile().empty()) {

                // Get the file name
                string fileName = config->RestartFile();

                // Check if the restart is a NetCDF
                if (fileName.substr(fileName.find_last_of('.') + 1) == "nc") {

                    // The restart is a NetCDF
                    NetcdfLock::Priority netcdfLock(OutputWriter::netcdfMutex());
                    particles->loadFromNetCDF(fileName,config);

                    // Check if the restart is a geojson
                } else if (fileName.substr(fileName.find_last_of('.') + 1) == "json") {

                    // The restart is a json
                    particles->loadFromJson(fileName);
                } else {

                    // the restart is a fortran style text file
                    particles->loadFromTxt(fileName);
                }

            }
        }

        if (world_rank == 0) {
            std::chrono::duration<double> setup=std::chrono::steady_clock::now()-setupStart;
            LOG4CPLUS_INFO(logger, "SETUP sec: " << setup.count());
        }

        // Read the window after the adjacent one while this one integrates (io.prefetch)
        int prefetchIdx=inputIdx+2*inputDirection;
        if (config->PrefetchForcing() && prefetchIdx>=0 && prefetchIdx<(int)config->NcInputs().size() &&
            oceanWindows.find(prefetchIdx)==oceanWindows.end() && !prefetch.pending()) {
            prefetch.start(prefetchIdx,[readWindow,prefetchIdx]() { return readWindow(prefetchIdx); });
        }

        // Check if it is a dry run
        if (!config->Dry()) {
            // Create a new Wacomm object
            Wacomm wacomm(config, oceanModelAdapter, sources, particles,weatherModelAdapter,waveModelAdapter,outputWriter,deviceForcing);

            // Run the model
            double cuda=0;

            int status = wacomm.run(t,p,cuda,nParticles,idx);
            
#ifdef USE_EMPI
            // check if process ended after malleable region
            if (status == ADM_ACTIVE) {
                // updata world_rank and size
                MPI_Comm_rank(ADM_COMM_WORLD, &world_rank);
                MPI_Comm_size(ADM_COMM_WORLD, &world_size);

                printf("world_size: %d\n", world_size);
            } else {
                // end the process
                break;
            }
#endif

            time_average += t;
            part_average += p;
            cuda_average += cuda;
        }
        // Go to the next input file
        idx++;
        oceanWindows.erase(inputIdx);
        weatherWindows.erase(inputIdx);
        waveWindows.erase(inputIdx);
    }

    // Wait for the queued outputs and report a failed write
    if (outputWriter) {
        auto flushStart=std::chrono::steady_clock::now();
        outputWriter->flush();
        std::chrono::duration<double> flush=std::chrono::steady_clock::now()-flushStart;
        LOG4CPLUS_INFO(logger, "FLUSH sec: " << flush.count());
    }
    if (world_rank == 0) {
        std::chrono::duration<double> run=std::chrono::steady_clock::now()-runStart;
        LOG4CPLUS_INFO(logger, "RUN sec: " << run.count());
    }

#ifdef USE_EMPI
    /* ending monitoring service */
    ADM_MonitoringService (ADM_SERVICE_STOP);
#endif

    // LOG4CPLUS_INFO(logger,  "Outer Cycle Time (Average): " << time_average / (idx-1));
    // LOG4CPLUS_INFO(logger,  "Outer Cycle Particles/sec (Average): " << part_average / (idx-1));
    // LOG4CPLUS_INFO(logger,  "Inner Cycle (Average) sec: " << cuda_average / (idx-1));
}
