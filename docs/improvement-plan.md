# WaComM++ improvement plan: Claude Code task brief

This note turns the [backend matrix evaluation](backend-matrix-evaluation.md#improvement-plan) into tasks that a coding agent can execute one at a time. It is written as a prompt. Open Claude Code at the repository root and ask, for example, *"Implement task C1 from docs/improvement-plan.md"*. Each task is self-contained: it states the evidence, the files, the approach, the invariants, the tests, the acceptance criteria, and the documentation that must change with it. Status: C5 (revision `59f9b91`, with fatal-error logging in `83e6337`), C1 (`32679ce`), C2 step 1 (`e2c9a21`), and atomic-free concentration counting (`aa8378f`) are implemented and were measured on `hhcpu` ([reruns](backend-matrix-evaluation.md#reruns-after-the-first-improvements)). C1 and C5 meet their acceptance criteria. C2 meets its efficiency criterion but not its time criterion, and step 2 is not implemented. C9 is done, C4 is closed short of its target, and C7 meets its target on three GPU generations ([C7 on the GPUs](backend-matrix-evaluation.md#c7-on-the-gpus)). C10–C12 come from the [cross-platform pass at `ed8f731`](backend-matrix-evaluation.md#cross-platform-pass-at-ed8f731). C10 and C11 are implemented and were measured in the [PurpleJeans pass with Open MPI 5](backend-matrix-evaluation.md#purplejeans-pass-with-open-mpi-5): C11 meets its multi-GPU target and misses its upload-uniformity target at three and four devices, and C10 misses its target. C13–C17 and N5 come from that pass. Nothing else here is implemented. The evidence is computational (timings, memory, and equivalence checks on the Sarno six-hour workload), not observational validation.

## Rules that apply to every task

Read [`AGENTS.md`](../AGENTS.md) first; it overrides this note. In short:

- One physical and numerical model. Serial, OpenMP, MPI, CUDA, forward, backward, and restart execution must integrate the same equations. No backend may contain a separate physical model, and adapters normalize data only.
- Keep the existing coding style, comment tone, and granularity. Do not reformat unrelated code.
- Computational tasks (C\*) must leave every particle state and gridded output bit-identical on CPU builds. Prove it with `mpi_decomposition_parity`, `mpi_openmp_single_worker_parity`, `mpi_openmp_multi_worker_parity`, `application_end_to_end`, `restart_format`, and an equivalence-gated rerun of the Sarno backend matrix (`sarno_backend_matrix.py run`).
- Numerical (N\*) and physical (P\*) tasks change the governing configuration. Each needs a mathematical description with every symbol and unit defined, verified peer-reviewed references, regression and backend-equivalence tests, forward/backward and restart analysis, and synchronized updates to [model.md](model.md), [configuration.md](configuration.md), the affected example guides, the main README, and [references.md](references.md). New behaviour is opt-in; the legacy operator stays available, so archived runs remain reproducible.
- Physical-time decisions round to a declared resolution; never cast with `int(...)`. Persisted particle state round-trips exactly.
- Run the documentation tests (`example_documentation`, `documentation_visuals`) for every change, plus the portable core, serial application, parallel, restart, and forward/backward tests for code changes. A skipped test is not a pass; report it as one.
- Commit one task per commit, with the evidence summarized in the message.

## Measured starting point

Revision `5a49653` (before the asynchronous and collective output commits `d960e54` and `27bb3ea`), `hhcpu` partition: 2 × Intel Xeon Gold 5520+ per node, 56 cores, 239 GiB. Sarno six-hour run, stochastic forward tracking, seed 5489; medians of three samples. All samples passed the exact equivalence gate.

| Configuration | $10^5$ particles/h solver (s) | $10^6$ particles/h solver (s) | CPU efficiency |
| --- | ---: | ---: | ---: |
| Serial | 73.10 | 731.2 | 100% |
| OpenMP 1×14 | 5.44 | – | 96% |
| OpenMP 1×28 | 3.59 | 35.89 | 73% |
| OpenMP 1×56 (best on one node) | 1.89 | 18.81 | 69% |
| MPI 2×1 | 43.84 | – | 83% |
| MPI 28×1 | 4.85 | 46.30 | 54–56% |
| MPI+OpenMP 4×14 | 2.35 | 23.28 | 56% |
| 4 nodes, MPI+OpenMP 16×14 (best overall) | – | 7.43 | 44% |

Other facts the tasks rely on:

- Peak resident memory is 3.8–5.1 GiB per MPI rank, because every rank reads and holds the full forcing.
- Time outside the solver (start-up, forcing input, output) is 8.1 s for OpenMP 1×56, 19.7 s for 28 ranks, and 23.5 s for 112 ranks on four nodes.
- At two ranks, rank 0 processed its block at 23,458 particles/s against the serial average of 25,309, while the solver interval scaled to 83% efficiency.

## Execution order

C5 first: it is small and protects every later experiment. Then C1 and C2; both are now measured ([reruns](backend-matrix-evaluation.md#reruns-after-the-first-improvements)). C2 step 2 is deferred, because the hourly Sarno output gathers particle states every interval and the step could save at most part of the 0.37 s distribution time. Most of the remaining time is outside the solver (70% of the four-node 16×14 application time), and in the full-socket OpenMP efficiency loss (96% at 14 threads, 72% at 56). The measurement at `a0ea55d` ([time outside the solver](backend-matrix-evaluation.md#time-outside-the-solver)) found that forcing preparation takes about 4.8 s and output 3.0 s. `io.async=true` hides most of the output, and four ranks per node read as fast as one process, while `numactl --interleave=all` left the OpenMP efficiency unchanged. Splitting the forcing timer at `9cd10e4` ([forcing preparation split](backend-matrix-evaluation.md#forcing-preparation-split)) found that half of it is the boundary-record append, whose duplicate-record check strides through memory. C9 removed it at `a9345dc` ([contiguous boundary-record check](backend-matrix-evaluation.md#contiguous-boundary-record-check)). Forcing preparation is now almost all reading, 2.4–2.5 s per run, and the asynchronous writer's queue limits the output section (0.6–1.9 s). C4 is implemented as `io.prefetch` at `b2195ce` but misses its acceptance ([forcing prefetch](backend-matrix-evaluation.md#forcing-prefetch)): output waits for the NetCDF lock the prefetch thread holds, and the reading thread slows the solver on fully used nodes. The lock handover (`929b4a8`) and the unpinned reading thread (`d47c35c`) removed the solver slowdown, but time outside the solver falls by at most 10% ([lock handover and prefetch affinity](backend-matrix-evaluation.md#lock-handover-and-prefetch-affinity)), because NetCDF reading and writing share one process-wide lock. C4 is closed short of its target; a reader process or non-NetCDF output would be a new task. C3 helps pure-MPI placements only, and C6 needs hardware counters first. C7 is done. On GPU nodes, C11 and C10 are implemented. At $10^5$ particles/hour the forcing upload is still 75% of the one-GPU solver, so C15 (overlapped upload) comes next for one-process runs, and C16, C17, and C14 for MPI+CUDA, in that order: C16 is small and removes 0.9 s from every one-rank run, C17 overlaps the particle copies and tests rank placement, and C14 removes the duplicate copies that C13 must otherwise guard against. C13 is small and protects every MPI+CUDA experiment; do it with C16. C12 is a small compatibility fix that can go at any time. C8 is independent. N1–N5 and P1–P4 are independent of the computational tasks and of each other, except that P1 and P2 share the stochastic-operator configuration design: do P1 first. Among the numerical tasks, N4 comes first: one GPU now integrates the $10^6$ particles/hour Sarno run in under 4 s, so the four-step convergence study costs minutes, and its result decides whether N1–N3 change the Sarno trajectories measurably. N5 is next, because it settles whether the CPU/GPU tolerances can be tightened. Among the physical tasks, P1 and P3 change particle depths and therefore the layered gridded concentrations, and P2 the horizontal spreading; P4 needs observational evidence of its parameters before it is implemented.

## Computational tasks

### C1. Balanced MPI particle decomposition

- **Evidence.** `Wacomm::run` in `Wacomm.cpp` splits the particle vector into contiguous blocks with `MPI_Scatterv`, and the remainder goes to rank 0. Particles are stored in emission order. Rank 0 therefore holds the oldest particles, which integrate the full interval, while recently emitted particles start part-way through it and land on the last rank. MPI efficiency is 83% at two ranks against 100% for two OpenMP threads, and every one-node hybrid placement is 24–32% slower than OpenMP 1×56. The OpenMP loop already uses `schedule(dynamic, 64)` for this reason.
- **Approach.** Assign particle $i$ to rank $i \bmod p$, or by a cost estimate (remaining physical time in the interval). Pack the send buffer in that order, and unpack the gathered buffer back to original indices, so the particle vector order after the interval is unchanged. Keep `send_counts`/`displs` consistent with the new packing. Apply the same change to the `USE_EMPI` path.
- **Invariant.** Each update depends only on the particle's own state and identity-keyed random numbers, so results must stay bit-identical for every $p$.
- **Tests.** Extend `MpiDecompositionTest.cpp` with a population in which young and old particles alternate, and assert exact equality with the serial result for $p=2,3,4$. Keep `application_end_to_end` passing at its current tolerances.
- **Acceptance.** Rerun the `hhcpu` 10⁵ suite with `hhcpu_backend_matrix_job.sh`. MPI 2×1 efficiency is at least 95%, and MPI+OpenMP 4×14 is within 5% of OpenMP 1×56. All samples pass equivalence.
- **Result.** Met at `94e9aa4` (jobs 1077483–1077485). MPI 2×1 efficiency is 99.3% and 4×1 is 98.8%. MPI+OpenMP 4×14 is 1.6% slower than OpenMP 1×56 at $10^5$ particles/hour and 1.5% at $10^6$; at `aa8378f`, after the concentration change sped up OpenMP 1×56 more, the gaps are 4.4% and 3.8%. All samples passed equivalence.
- **Documentation.** [parallelism.md](parallelism.md), the [backend matrix evaluation](backend-matrix-evaluation.md) (new results section; keep the old numbers as history), and the README performance summary.

### C2. Shrink the serial rank-0 section and keep particles resident

- **Evidence.** Every solver interval runs source emission, packing, scatter, gather, unpacking, dead-particle removal (`erase/remove_if`), and `Concentration::evaluate` on rank 0, and moves the whole population twice. Four nodes give 2.53× over one node on four times the cores (63% relative efficiency).
- **Approach.** Step 1: parallelize the pack and unpack loops with OpenMP (`#pragma omp parallel for`), matching the existing pragma style. Step 2: keep particles resident on their owning rank across intervals. Rank 0 emits and distributes only new particles. Each rank removes its own dead particles. Concentration is accumulated per rank and reduced with `MPI_Reduce` in the identical summation order (see the invariant). Particle states are gathered to rank 0 only at output and restart cadence.
- **Invariant.** Particle states stay bit-identical. Floating-point concentration sums may change summation order. If they do, either keep a deterministic order (gather counts in particle-index order) or declare and test a tolerance, and document it in [testing.md](testing.md). Exact equality is preferred. Restart files must be identical whatever the decomposition.
- **Tests.** `mpi_decomposition_parity`, `mpi_openmp_multi_worker_parity`, `restart_format`, and a new test that restarts a 3-rank run on 2 ranks and compares it with the continuous run.
- **Acceptance.** The four-node 16×14 solver time at 10⁶ particles/hour falls from 7.43 s to at most 5.5 s, and relative four-node efficiency rises above 80%.
- **Before step 2.** The [load-balance model](backend-matrix-evaluation.md#load-balance-model) predicts that C1 alone brings 16×14 to about 6.1 s. Rank-0 concentration is 0.47 s of the 7.43 s, so the dense `MPI_Reduce` above would move more data than it saves (a $3\times30\times1135\times1528$ `float` grid, about 624 MB per interval). The Sarno outputs are hourly, so states are gathered every interval anyway. Step 2 waits for the `DISTRIBUTE`/`COLLECT` timings of the rerun. FlexMPI/EMPI changes the rank count between windows, so resident particles would also need redistribution there.
- **Result.** At `aa8378f` (jobs 1077962–1077964) the four-node 16×14 solver time at $10^6$ particles/hour is 5.65 s, against 7.43 s at `5a49653` and 6.01 s at `94e9aa4`: 0.15 s above the 5.5 s target. Relative four-node efficiency is 80.3% (80.1–80.5% over the samples), just above the 80% target. Step 1's OpenMP packing left distribution and collection at 0.37 s and 0.21 s. The `omp atomic` concentration counting, 0.48 s at 16×14 and 0.79 s at OpenMP 1×56, was replaced by owner-partitioned counting with identical counts, which takes 0.09 s and 0.07 s including the land mask. Because the Sarno run gathers states every interval for its hourly output, step 2 can save at most part of the 0.37 s distribution. C3 and C4 address the 12–13 s outside the solver and are the larger remaining terms.
- **Documentation.** [parallelism.md](parallelism.md), [restart.md](restart.md), the backend matrix evaluation, and the README.

### C3. One forcing copy per node

- **Evidence.** Each rank holds 3.8–5.1 GiB. Non-solver time grows from 8.1 s (one process) to 19.7 s (28 ranks reading the same NFS files). Rank count per node is capped by memory, and `hhcpu` grants only 56 GiB unless `--mem=0` is requested.
- **Approach.** In `WacommPlusPlus.cpp`, where each rank calls `adapter->process()`, split `MPI_COMM_WORLD` with `MPI_Comm_split_type(MPI_COMM_TYPE_SHARED)`. One rank per node reads the record into an `MPI_Win_allocate_shared` window, and the other ranks map the same memory (Hoefler et al., 2013). Simpler first step: read on world rank 0 and `MPI_Bcast` the arrays. Adapters must keep validating metadata before exposing fields. The shared window holds read-only normalized fields; no adapter may change physics.
- **Invariant.** Forcing values on every rank are byte-identical to the single-reader result.
- **Tests.** A two-rank test that compares checksums of every forcing array against a serial read. `application_end_to_end` on two ranks.
- **Acceptance.** Peak node memory for 28 ranks is under 1.3× that of one rank. Non-solver time for 28 ranks is within 20% of one process.
- **Measured.** At `a0ea55d`, four ranks per node prepare forcing as fast as one process (slowest rank 4.86 s against 4.83 s); 28 ranks per node take 10.49 s. C3 therefore mainly helps pure-MPI placements and memory per node.
- **Documentation.** [parallelism.md](parallelism.md), [build.md](build.md) (MPI-3 requirement), the backend matrix evaluation, and the README.

### C4. Overlap forcing input with solving

- **Evidence.** At 10⁵ particles/hour, 81% of the fastest application run (OpenMP 1×56: 1.89 s solver, 8.1 s other) is outside the solver.
- **Approach.** The timings were measured at `5a49653`, before asynchronous output (`io.async`, `OutputWriter`, revision `d960e54`). First rerun the suite with `io.async=true` to separate output from input time. Then double-buffer the ocean (and weather and wave) adapter for record $k+1$ and read it on a separate thread while interval $k$ integrates. The interval loop, the backward ordering (`ocean_time_direction`), and the restart checkpoint logic (`NumericalHelpers::activeInterval`) must stay the only places that decide which record is used.
- **Invariant.** Results are bit-identical, forward and backward, continuous and restarted.
- **Tests.** Forward and backward `application_end_to_end`, `restart_format`, and a test forcing a slow reader (an injected delay) to prove the solver waits for the record.
- **Acceptance.** For OpenMP 1×56 at 10⁵ particles/hour, non-solver time falls by at least 40%.
- **Measured.** At `a0ea55d`, `io.async=true` was tried as this task's first step. For OpenMP 1×56 at $10^5$ particles/hour, forcing preparation takes 4.83 s and output 2.97 s of the 9.75 s run. Asynchronous output cuts the output section to 0.03 s plus a 0.56 s final flush, but adds 1.1 s to forcing preparation: 8.47 s in all. At `9cd10e4` the [forcing preparation split](backend-matrix-evaluation.md#forcing-preparation-split) found that the NetCDF lock wait is zero. Reading takes 2.2–2.5 s, normalization 0.02–0.07 s, and the boundary-record append 2.3–2.4 s, growing by 1.0 s under `io.async`. C9 makes the append's duplicate check contiguous first; prefetching then has only the reads to hide.
- **Implemented.** `io.prefetch=true` (off by default) reads input $k\pm2$ on one prefetch thread per process while window $k$ integrates and is written, at most one window ahead ([forcing prefetch](parallelism.md#forcing-prefetch)). The thread runs the unchanged adapters under the process-wide NetCDF lock, which collective writes now also take, and never calls MPI. Boundary-record assembly, regridding, and record selection stay on the solver thread. The memory check counts the third resident window. `forcing_prefetch` forces a 300 ms reader on another thread and checks waiting, the one-window limit, and error propagation. `application_end_to_end` runs four windows forward and backward with and without prefetch, and a forward run restarted after the first hour with prefetch. Histories and gridded counts are byte-identical, and the prefetch engaged in every multi-window run of the serial, OpenMP, MPI, and MPI+OpenMP builds. The `FORCING sec:` line adds `prefetch:` and `background:`, and the backend matrix accepts `--io-prefetch`.
- **Result.** At `b2195ce` (jobs 1083152–1083156), for OpenMP 1×56 at $10^5$ particles/hour, time outside the solver falls from 6.08 to 5.62 s (−8%) with synchronous output and grows from 4.82 to 4.96 s (+3%) with `io.async=true`: the 40% target is not met. Forcing preparation on rank 0 falls by 0.8–1.6 s, but output grows by 0.2–1.5 s, consistent with output waiting for the NetCDF lock held by the prefetch thread for a whole file. Solver time grows on nodes where every core runs a solver thread: 0.62 → 1.43 s for four-node 16×14. Serial runs gain 1.4–1.6 s and MPI 112×1 1.7 s. Peak memory grows by one 1.76 GB window. The option stays off by default. Remaining steps: take the NetCDF lock per variable read rather than per file, and leave one core per process for the reading thread; then remeasure.
- **Lock handover.** Output, saved input, restart loading, and forcing reads on the solver thread now take the NetCDF lock with priority (`NetcdfLock.hpp`). Before each ocean variable read, the prefetch thread releases the lock to any waiting priority thread. `netcdf_lock` checks the handover with a 20-read yielding reader and fails with the yield disabled. Reserving a core is a launch choice (OpenMP 1×55, MPI+OpenMP 4×13 and 16×13).
- **Affinity.** A probe at `b2195ce` (job 1083333) showed the prefetch thread allowed only the master thread's core under `OMP_PROC_BIND`. At `d47c35c` it allows itself every processor of the OpenMP places on Linux, and the backend matrix gains `--spare-cores`.
- **Result after both changes.** At `d47c35c` (jobs 1083334–1083344, all 104 samples equivalent, baselines at the same revision), the four-node 16×14 solver takes 0.73 s with prefetch against 1.43 s at `b2195ce` and 0.62 s without. For OpenMP 1×56, time outside the solver falls by 10% synchronous (5.44 → 4.87 s) and by 3% with `io.async=true` and a spare core (4.63 → 4.50 s): the 40% target is not met. Application differences of the threaded tuples lie within overlapping sample ranges; asynchronous 4×13 with prefetch is 1.0 s slower in median. NetCDF reading (about 2.4 s) and synchronous output (2.7–3.0 s) share one process-wide lock, so with asynchronous output the solver thread waits 2.5–3.0 s for the prefetched window. A spare core gives no further gain. `io.prefetch` stays off by default.

### C5. Fail fast on resource limits

- **Evidence.** `send_counts` and `displs` are `int`, and `(int)(particlesPerProcess + spare)` truncates silently above $2^{31}-1$ particles. 1,000,000 particles/hour sustained for 90 days is $2.16\times10^9$. On `hhcpu` the 28-rank runs were killed by the cgroup out-of-memory handler with exit 137, without any WaComM++ message.
- **Approach.** Before the scatter, if a count or displacement exceeds `INT_MAX`, stop with an explicit error naming the limit, or use MPI-4 large-count calls (`MPI_Scatterv_c`) where the library provides them, behind a compile-time check. At start-up, estimate per-rank forcing bytes from the adapter dimensions and compare ranks-per-node × bytes with the cgroup limit (`/sys/fs/cgroup/.../memory.max` or `memory.limit_in_bytes`) or `MemAvailable`. Warn above 80%, and stop with a clear message above 100% unless the user overrides.
- **Tests.** A unit test for the count guard with a mocked size. A unit test for the memory estimate against known array sizes.
- **Acceptance.** An oversubscribed launch prints a WaComM++ error before reading forcing.
- **Result.** Met at `aa8378f` (job 1078221). Under the 56 GiB default `hhcpu` grant, MPI 28×1 stopped after 1.1 s with a peak resident set of 26 MB, before reading forcing. Rank 0 logged `28 rank(s) x 4.13 GiB = 115.59 GiB against 56.00 GiB` with the cgroup file as its source, every rank logged the error, and the exit status was 1. Before `83e6337` the log line was lost when the uncaught exception ended the process.
- **Documentation.** [parallelism.md](parallelism.md) and [configuration.md](configuration.md), if an override key is added.

### C6. NUMA placement and the full-socket efficiency drop

- **Evidence.** OpenMP efficiency is 96% at 14 threads, 73% at 28 (one full socket), and 69% at 56. The rank-0 particle rate of MPI 28×1 falls by a similar fraction, so the loss is shared-resource contention, not OpenMP overhead. Forcing arrays are first-touched by the reading thread, so at 56 threads half the cores read remote memory.
- **Approach.** First measure: run `perf stat` (or LIKWID) on OpenMP 1×14, 1×28, and 1×56 to record memory bandwidth, LLC misses, and clock. Then test parallel first-touch initialization of the adapter arrays and `numactl --interleave=all`, and keep the variant only if it is faster.
- **Invariant.** Results are bit-identical.
- **Acceptance.** Either a documented 10% gain at 56 threads, or a documented counter-based explanation in the backend matrix evaluation of why there is none.
- **Measured.** `numactl --interleave=all` left OpenMP efficiency at 71.2% (56 threads) and 73.1% (28), against 71.4% and 73.2% without, and slowed forcing preparation by 0.6 s. Page placement is not the cause; hardware counters are needed before any code change.

### C7. Persistent CUDA device state

- **Evidence.** Each interval allocates device forcing, copies every time record, and frees it again inside the solver interval (`CUDA HOST2DEV`, `cudaFree` block in `Wacomm.cpp`). On rainbow (RTX 4080 SUPER, job 1754) the upload is 41% of the CUDA solver time at $10^5$ particles/hour and 10% at $10^6$. With two and four MPI ranks on the one GPU, each rank repeats it over the shared PCIe link, and the per-rank upload grows from 0.47 s to 0.85 s and 1.66 s ([backend matrix evaluation](backend-matrix-evaluation.md#results-on-rainbow-cpu-and-cuda)).
- **Approach.** Allocate once per run, and upload only the new record per interval. Log a warning when more ranks than visible devices share a GPU.
- **Tests.** `cuda_particle_parity` on the CUDA host, and the GPU tolerance rules in [testing.md](testing.md).
- **Acceptance.** `CUDA HOST2DEV` time per interval falls by at least the share of unchanged records.
- **Implemented.** `cd2a3bf` keeps one set of device forcing arrays per GPU for the whole run and reuses the boundary record shared by consecutive windows with a device-to-device copy, forward and backward ([CUDA device forcing](parallelism.md#cuda-device-forcing)). At start-up, the first rank of each node warns when its ranks share a GPU. `cuda_device_forcing` compares every device array with the host window after each upload, and `application_end_to_end` requires the reuse in its second window. The CPU suites pass unchanged, but the CUDA build, its tests, and the Sarno measurement have not yet run on a GPU: the rainbow test job is queued. Acceptance is therefore open.
- **Result.** At `ed8f731` the CUDA builds pass on an RTX PRO 6000 Blackwell (sm_120), an RTX 4080 SUPER (sm_89), and four V100s (sm_70), with zero `compute-sanitizer` memcheck errors. In the Sarno suites at $10^5$ particles/hour, later windows upload in 29% (RTX 4080 SUPER), 32% (RTX PRO 6000), and 44% (V100) of the first window's time, which meets the acceptance criterion. All CUDA samples passed the equivalence gate ([C7 on the GPUs](backend-matrix-evaluation.md#c7-on-the-gpus)).

### C8. Heterogeneous-core awareness

On hybrid-core CPUs (Apple M-series, Intel hybrid), document a performance-cores-only default thread count and report per-core-class efficiency in the benchmark collector.

### C9. Contiguous boundary-record append and duplicate check

- **Evidence.** `OceanModelAdapter::appendBoundaryRecord` takes 2.3–2.4 s of the 4.8 s forcing preparation per run on `hhcpu` (OpenMP 1×56, $10^5$ particles/hour), and 3.4 s with `io.async=true` ([forcing preparation split](backend-matrix-evaluation.md#forcing-preparation-split)). Each Sarno file already holds the next file's first record, so the append always takes its duplicate path. That path compares the endpoint and the adjacent record cell by cell with the vertical index innermost, striding by a whole horizontal layer at every step. For files without a duplicate endpoint, the append copies every field twice, element by element, in the same order.
- **Approach.** Each time record of `zeta`, `u`, `v`, `w`, and `akt` is contiguous. Compare the duplicate records in storage order, in parallel under OpenMP, with the same `!=` test. Copy the window's records as one block into arrays that hold the extra record, and adopt them without a second copy.
- **Invariant.** The appended arrays are bit-identical, so results are bit-identical, forward and backward, continuous and restarted. The duplicate check accepts and rejects the same records: numerical equality per value, so $-0$ matches $+0$. When several fields conflict, the error now names the first conflicting field in the order elevation, horizontal velocity, vertical fields, rather than the field of the first conflicting cell. The chronology check is unchanged.
- **Tests.** A test that compares the appended arrays with an element-wise reference for prepend and append, and that checks the duplicate path's acceptance and per-field rejection. Also the forward and backward `application_end_to_end` and `restart_format`.
- **Acceptance.** The boundary-record time falls by at least 75% on `hhcpu`, synchronous and asynchronous.
- **Implemented.** First, `7671ddd` copied the window's records as one block and the boundary record as another into arrays one record longer, which the window then owns without a second copy. The single-threaded copy keeps the pages' first touch on the same thread as before. On an Apple M4 Max, appending to a 1.7 GB window took 0.03–0.12 s instead of 3.0 s. On `hhcpu` the Sarno boundary time did not change (2.33–2.38 s per run, job 1082912), which revealed the duplicate path. The next revision compares the duplicate records contiguously. On the M4 Max, at the Sarno window size of $2 \times 31 \times 1135 \times 1528$, the check took 0.03–0.08 s instead of 1.5 s, serial or with OpenMP. `boundary_record` covers both paths.
- **Result.** On `hhcpu` at `a9345dc` (jobs 1082993–1082996, all samples equivalent), the boundary record takes 0.12–0.22 s per run for multithreaded tuples, synchronous and asynchronous, instead of 2.3–3.4 s. That is a 93–95% reduction, which meets the target. Serial runs fall by 63% (2.35 → 0.86 s) and MPI 112×1 by 51% (3.00 → 1.47 s), below it, because they compare on one thread. OpenMP 1×56 takes 7.90 s synchronous and 6.71 s with `io.async=true`, instead of 10.03 and 8.65 s ([contiguous boundary-record check](backend-matrix-evaluation.md#contiguous-boundary-record-check)).

### C10. One GPU per MPI rank

- **Evidence.** Every rank uses devices $0,\dots,g-1$ of the GPUs it sees (`cudaSetDevice(i)` for every `i` below the device count in `Wacomm.cpp`). On PurpleJeans, MPI+CUDA 4×1 with four V100s integrates the $10^5$ particles/hour Sarno run in 8.82 s, against 1.63 s for CUDA 1×1 on one V100. On sunbow, four ranks on one GPU each upload 3.6× slower than one rank ([cross-platform pass](backend-matrix-evaluation.md#c7-on-the-gpus)).
- **Approach.** Split `MPI_COMM_WORLD` with `MPI_Comm_split_type(MPI_COMM_TYPE_SHARED)`. Give each rank the device of its node-local rank modulo the visible device count, and keep the multi-device path for a single rank that owns several devices. Log the rank-to-device map with PCI bus identifiers. Keep the existing warning when ranks share a device.
- **Invariant.** Particle results within the documented GPU tolerance of the serial build and bit-identical between device assignments, forward and backward, continuous and restarted.
- **Tests.** `cuda_particle_parity`, `cuda_device_forcing`, `application_end_to_end` in the MPI+CUDA build on a node with at least two GPUs, and a unit test of the device map for 1–8 local ranks and 1–4 devices.
- **Acceptance.** On four V100s, MPI+CUDA 4×1 is at least as fast as CUDA 1×1 at $10^6$ particles/hour.
- **Implemented.** `NumericalHelpers::deviceAssignment` gives node-local rank $r$ of $L$ the devices $d$ with $d \bmod L=r$ when $L$ is below the visible count $G$, and device $r \bmod G$ otherwise. `WacommPlusPlus.cpp` computes the node-local rank with `MPI_Comm_split_type`, `Wacomm.cpp` selects only the assigned devices, rank 0 logs its assignment, and `main.cpp` warns from the assigned devices' PCI identifiers ([GPU assignment](parallelism.md#gpu-assignment)). `numerical_helpers` checks the map for 1–8 devices and 1–40 ranks.
- **Result.** Measured on PurpleJeans with Open MPI 5 ([PurpleJeans pass](backend-matrix-evaluation.md#purplejeans-pass-with-open-mpi-5)), all samples equivalent. At $10^5$ particles/hour, MPI+CUDA 8×1 on four V100s is 6.26× faster than at `24a157b` (17.41 → 2.78 s) and 2×1 2.13× faster; tuples with one GPU are unchanged. The acceptance target is not met: at $10^6$ particles/hour MPI+CUDA 4×1 on four V100s takes 7.41 s against 4.46 s for CUDA 1×1 on one (0.60×). Rank 0 then uploads in 6.1 s instead of 1.2 s while the other ranks upload, and distributing and collecting the particles adds 3.8 s; the device work per rank falls fourfold (1.46 → 0.36 s). C16, C17, and C2 step 2 address those terms.

### C11. Concurrent pinned forcing upload

- **Evidence.** `uploadForcing` copies each window to device 0, then device 1, and so on, with synchronous `cudaMemcpy` from pageable host memory. The upload per run is 1.20, 2.35, and 4.71 s for one, two, and four V100s, 74–93% of the CUDA solver at $10^5$ particles/hour, while the remaining solver time stays at 0.38–0.43 s ([C7 on the GPUs](backend-matrix-evaluation.md#c7-on-the-gpus)).
- **Approach.** Register the host window once (`cudaHostRegister`) or stage it through `cudaMallocHost` buffers, and upload to every device at once, one stream and one host thread per device. Where device memory holds two windows, upload window $k+1$ while window $k$ integrates, and keep the C7 boundary-record copy.
- **Invariant.** Device arrays bit-identical to the current upload (`cuda_device_forcing` compares them with the host window), so particle results are unchanged, forward and backward.
- **Tests.** `cuda_device_forcing` for one and several devices, `cuda_particle_parity`, and the forward and backward `application_end_to_end`.
- **Acceptance.** Upload time per run independent of the device count within 20%, and CUDA 1×1 with four GPUs faster than with one at $10^6$ particles/hour.
- **Implemented.** `uploadForcing` runs one host thread per used device, each selecting its own device and writing only that device's arrays. When `sched_getaffinity` allows the process fewer processors than it uses devices, as for a bound rank or a bound OpenMP master thread, the uploaded records of the five fields are page-locked with `cudaHostRegister` for the upload and unregistered after it; otherwise the pageable copies are kept ([CUDA device forcing](parallelism.md#cuda-device-forcing)). Device arrays are bit-identical; `cuda_device_forcing` and `compute-sanitizer` memcheck pass.
- **Result.** At $10^5$ particles/hour on PurpleJeans, the CUDA 1×1 upload per run is 1.16, 1.24, 1.68, and 1.48 s on one to four V100s, against 1.17, 2.34, 3.52, and 4.76 s at `24a157b`; CUDA 1×1 on four GPUs is 2.84× faster than before. The first criterion is met up to two devices and missed at three and four (+45% and +28%). The second is met: at $10^6$ particles/hour CUDA 1×1 on four GPUs takes 3.88 s against 4.46 s on one (1.15× faster). Page-locking every multi-device upload sped up bound processes but slowed the unbound CUDA build on four GPUs from 1.93 to 2.30 s, which the processor-count rule avoids. C15 and C17 address the remaining upload and particle-copy time.

### C12. CUDA 13 compatibility

- **Evidence.** `main.cpp` logs `cudaDeviceProp::memoryClockRate`, which CUDA 13 removed. sunbow's only installed toolkit directory (CUDA 13.2.1) was empty, so this pass used CUDA 12.8 and did not compile with CUDA 13.
- **Approach.** Read the memory clock with `cudaDeviceGetAttribute(&value, cudaDevAttrMemoryClockRate, device)`, available in CUDA 12 and 13, and keep the logged bandwidth formula.
- **Tests.** The CUDA builds with CUDA 12.8 and with CUDA 13; add a CUDA 13 build to the GPU test matrix.
- **Acceptance.** The CUDA builds configure, build, and pass their tests with both toolkits.

### C13. Fail fast on device memory

- **Evidence.** One Sarno forcing window takes about 1.7 GB on a device, and every rank keeps its own copy on each GPU it uses. On PurpleJeans, 32 ranks sharing one 32 GB V100 stop with `CUDA ERROR: out of memory` in `uploadForcing` after the forcing has been read, in the baseline and in the C10 build alike; 16 ranks per V100 run ([PurpleJeans pass](backend-matrix-evaluation.md#purplejeans-pass-with-open-mpi-5)). C5 checks host memory only.
- **Approach.** Before the first upload, estimate the device bytes of one window from the adapter dimensions (the five fields of `DeviceForcing`, plus the particle buffers), gather the number of ranks per used device on each node (the PCI identifiers already gathered in `main.cpp`), and compare ranks × bytes with `cudaMemGetInfo` of that device. Warn above 80% and stop with an error naming the device, the ranks, and the estimate above 100%, before reading forcing.
- **Invariant.** No change to results; launches that fit are unaffected.
- **Tests.** A unit test of the estimate against known array sizes, and a mocked device-capacity test of the warning and the error.
- **Acceptance.** MPI+CUDA 32×1 on one V100 stops with a WaComM++ error before reading forcing.
- **Documentation.** [parallelism.md](parallelism.md#gpu-assignment) and the backend matrix evaluation.

### C14. One device forcing copy per GPU

- **Evidence.** Ranks that share a GPU upload the same window to it, once each, and hold one copy each: MPI+CUDA 8×1 on four V100s uploads 2× the bytes of 4×1 and caps ranks per GPU at about 18 (C13). C3 addresses the same duplication in host memory.
- **Approach.** On each node, let the lowest local rank that uses a device own its `DeviceForcing` arrays, export them with `cudaIpcGetMemHandle`, and broadcast the handles over the node communicator; the other ranks of that device open them with `cudaIpcOpenMemHandle` and only read. The owner uploads and a node barrier orders the upload before any kernel reads the window. Keep the private copy as the fallback where IPC is unavailable (EMPI, Windows, MIG).
- **Invariant.** Device arrays bit-identical to the private upload; particle results unchanged.
- **Tests.** `cuda_device_forcing` with two ranks on one device comparing the mapped arrays with the host window, and `application_end_to_end` on two ranks in the MPI+CUDA build.
- **Acceptance.** MPI+CUDA 8×1 on four V100s uploads in the time of 4×1 within 20%, and 32 ranks fit on one V100.

### C15. Overlap the forcing upload with the kernels

- **Evidence.** After C11, CUDA 1×1 on one V100 integrates the Sarno run at $10^5$ particles/hour in 1.58 s, of which the upload takes 1.18 s (75%) and the GPU section, particle copies and kernels, 0.14 s ([PurpleJeans pass](backend-matrix-evaluation.md#purplejeans-pass-with-open-mpi-5)). C11 page-locks the window only for its own upload and only when the process has fewer processors than devices.
- **Approach.** Register the adapter's window arrays once per run (they are reused across windows), upload with `cudaMemcpyAsync` on a copy stream, and, where device memory holds a second window, upload window $k+1$ while window $k$ integrates. The boundary-record device copy of C7 and the record selection by the interval loop stay unchanged.
- **Invariant.** Device arrays bit-identical; results unchanged, forward and backward, continuous and restarted.
- **Tests.** `cuda_device_forcing` with the overlapped path, and the forward and backward `application_end_to_end`.
- **Acceptance.** `CUDA HOST2DEV sec:` of later windows falls by at least 50% on the V100 at $10^5$ particles/hour.

### C16. No particle exchange for a single rank

- **Evidence.** With one MPI rank, `Wacomm::run` still packs the population into the send buffer, calls `MPI_Scatterv` and `MPI_Gatherv` on itself, and unpacks it. On PurpleJeans at $10^5$ particles/hour this takes 0.49 s (`DISTRIBUTE sec:`) and 0.43 s (`COLLECT sec:`) per run, so MPI+CUDA 1×1 integrates in 2.51 s against 1.58 s for the CUDA build on the same V100, with the same upload and GPU section.
- **Approach.** When the communicator has one rank, integrate the particle vector in place, as the non-MPI path does, and skip packing, the collective calls, and unpacking. The same applies to the `USE_EMPI` path while it holds one rank. This is the degenerate case of C2 step 2.
- **Invariant.** Bit-identical results; the decomposition of more than one rank is unchanged.
- **Tests.** `mpi_decomposition_parity` with one rank, and `application_end_to_end` with one rank in the MPI build.
- **Acceptance.** MPI+CUDA 1×1 and MPI 1×1 within 3% of the CUDA and serial builds.

### C17. Persistent page-locked particle sections and rank placement for MPI+CUDA

- **Evidence.** In `Wacomm::run` the particle section of each device is copied from `particlesHost`, allocated with `malloc` every interval, and the device section is allocated and freed every interval. `cudaMemcpyAsync` from pageable memory returns only after the host side of the copy, so the per-device uploads of one process do not overlap. At $10^6$ particles/hour on PurpleJeans, CUDA 1×1 on four V100s spends 2.39 s of its solver time outside the forcing upload against 3.26 s on one, 1.36× faster on four times the devices. With several bound ranks, each rank's forcing upload slows with the number of ranks that upload at once: 1.20 s for one rank, 2.51 s for each of two ranks on two GPUs, and 5.6–6.1 s for each of four ranks on four GPUs at $10^5$ and $10^6$ particles/hour, while one unbound process uploads to the four GPUs in 1.48–1.79 s. Consecutive ranks are bound to consecutive cores of the first package, so the host side of their copies shares one package's memory and the processor link to the other package's GPUs; this is a hypothesis to test, not a measurement.
- **Approach.** Allocate the host particle buffer with `cudaMallocHost` (or register it) and the device sections once per run, growing them only when the local count grows, so the per-device copies and kernels overlap. Measure MPI+CUDA 4×1 with ranks spread over both packages (`--map-by ppr:2:package`) and with each rank bound to the package of its GPU (`nvidia-smi topo -m`), and document the placement in [parallelism.md](parallelism.md#gpu-assignment).
- **Invariant.** Bit-identical particle results; device sections and their order are unchanged.
- **Tests.** `cuda_particle_parity` with one and several devices, `cuda_device_forcing`, and the MPI+CUDA `application_end_to_end`.
- **Acceptance.** At $10^6$ particles/hour, CUDA 1×1 on four V100s at least 2× faster than on one, and MPI+CUDA 4×1 rank-0 upload within 20% of the one-rank upload.

## Numerical tasks

### N1. Position-dependent zonal metric

Evaluate $D_x$ at the particle latitude instead of on the cell's southern node line, which removes the documented relative bias $\tan\phi\,\eta\,\Delta\phi$ ([model](model.md#metric-conversion-and-position-update)). Here $\phi$ is latitude (rad), $\eta$ the dimensionless northward fraction of the cell, and $\Delta\phi$ the cell's latitude span (rad). Offer it as configuration, apply it identically on CPU and CUDA, and show the 0.018 m endpoint error of `application_end_to_end` fall toward round-off.

### N2. Horizontal Courant check

Warn, or optionally limit, when the dimensionless index increment $|\Delta x|/D_x$ exceeds a declared fraction of a cell. $\Delta x$ is the substep displacement in metres and $D_x$ the local cell width in metres. Add a step-convergence test with a sheared current.

### N3. Higher-order boundary fallback

Replace the first-order Euler fallback that the midpoint step uses near coasts and open boundaries with a clipped-stage midpoint. Verify the order with the `particle_physical_interval` sheared-current case near a boundary.

### N4. Application step-convergence study

Bilinear and trilinear sampling has discontinuous derivatives at cell faces, so second order is not guaranteed on real forcing (Nordam and Duran, 2020). Run the deterministic Sarno configuration at `physics.dti` = 120, 60, 30, and 15 s. Report the endpoint separation against the 15 s run (m) and the observed order per halving, $\log_2(e_{2\Delta t}/e_{\Delta t})$. Publish the result as a figure with its data table. This is verification of the discrete operator, not validation.

### N5. Declared floating-point contraction policy

CPU and CUDA particle positions agree within $2\times10^{-7}$ m on the Sarno run ([testing](testing.md)), not bit for bit. `nvcc` contracts multiply–add pairs into fused multiply–add instructions by default (`-fmad=true`), while the portable x86-64 CPU builds, compiled without an FMA target, round every product; only `PolygonRelease.cpp` declares `-ffp-contract=off`. A fused operation rounds once instead of twice, so the two backends evaluate the same expression with different rounding (Goldberg, 1991). Add an opt-in build option that compiles CUDA with `-fmad=false` and the CPU sources with `-ffp-contract=off`, record it in the reproducibility manifest, and measure in `cuda_particle_parity` whether deterministic positions then agree exactly, apart from the documented one-ulp `exp` difference in health. Report the cost on the V100 and keep the default unchanged unless the gap is negligible. The GPU tolerances in [testing.md](testing.md) stay the acceptance criterion either way.

## Physical tasks

### P1. Standard random-displacement vertical diffusion

Add an opt-in operator

$$
\Delta z = \frac{\partial K_v}{\partial z}\,\Delta t + \sqrt{2K_v\!\left(z+\tfrac12\frac{\partial K_v}{\partial z}\Delta t\right)\Delta t}\;Z,
$$

with $K_v$ the vertical diffusivity (m² s⁻¹), $z$ depth (m), $\Delta t$ the substep (s), and $Z$ a standard normal variate from the existing keyed generator (Visser, 1997). Keep the legacy $\sigma_k K_v c_r Z\sqrt{\Delta t/\Delta t_0}$ form as the default for archived runs. Test a well-mixed-condition case: an initially uniform particle distribution must stay uniform in a non-uniform $K_v(z)$ profile. Apply the operator identically in CUDA.

### P2. Horizontal diffusivity in physical units

Offer $\Delta x_h=\sqrt{2K_h\Delta t}\,Z$ with $K_h$ in m² s⁻¹, either constant or scale-dependent after Okubo (1971), as an alternative to the legacy displacement scale $\sigma$ (m) tied to `dti`. Document the conversion $K_h=\sigma^2/(2\Delta t_0)$ for reproducing archived runs, and test the variance growth $\langle\Delta x^2\rangle = 2K_h t$.

### P3. Time-dependent vertical coordinate

The depth mapping uses $z_w=h\,|\sigma_w|$ without free-surface elevation $\zeta$ or ROMS stretching ([model](model.md#vertical-coordinate-mapping)). Offer the full ROMS transform of $(\sigma, \zeta, h)$ for both `Vtransform` options (Shchepetkin and McWilliams, 2005) as explicit configuration, with an adapter fixture for each stretching type and an extended `vertical_coordinate_round_trip` test.

### P4. Shoreline interaction

Add an explicit, documented beaching and refloating parameterization as a separate opt-in boundary operator instead of relying on reflection or constraint. It must state its empirical basis, units, and scope; reflection stays the default.

## How to verify on the cluster

Local checks first: configure the portable core, the serial application, and the OpenMP and MPI builds, then run the full CTest suite. For computational tasks, repeat on `hhcpu`:

```bash
sbatch examples/wacomm-sarno-lite/tools/hhcpu_backend_test_job.sh
```

```bash
sbatch examples/wacomm-sarno-lite/tools/hhcpu_backend_matrix_job.sh 100000 hh-q100000 serial:1:1:0 omp:1:56:0 mpi:2:1:0 mpi:28:1:0 mpi-omp:4:14:0
```

```bash
sbatch --nodes=4 examples/wacomm-sarno-lite/tools/hhcpu_backend_matrix_job.sh 1000000 hh4-q1000000 serial:1:1:0 mpi-omp:16:14:0 mpi-omp:8:28:0
```

Compare against [`results-hhcpu.json`](figures/backend-matrix-hhcpu/results-hhcpu.json). Use a new suite root for each revision: never pool samples from different revisions.

## References

- Goldberg, D. (1991). What every computer scientist should know about floating-point arithmetic. *ACM Computing Surveys*, 23(1), 5–48. [doi:10.1145/103162.103163](https://doi.org/10.1145/103162.103163).
- Hoefler, T., Dinan, J., Buntinas, D., Balaji, P., Barrett, B., Brightwell, R., Gropp, W., Kale, V., and Thakur, R. (2013). MPI + MPI: a new hybrid approach to parallel programming with MPI plus shared memory. *Computing*, 95(12), 1121–1136. [doi:10.1007/s00607-013-0324-2](https://doi.org/10.1007/s00607-013-0324-2).
- Hoefler, T., and Belli, R. (2015). Scientific benchmarking of parallel computing systems. *Proceedings of SC15*, article 73. [doi:10.1145/2807591.2807644](https://doi.org/10.1145/2807591.2807644).
- Nordam, T., and Duran, R. (2020). Numerical integrators for Lagrangian oceanography. *Geoscientific Model Development*, 13(12), 5935–5957. [doi:10.5194/gmd-13-5935-2020](https://doi.org/10.5194/gmd-13-5935-2020).
- Okubo, A. (1971). Oceanic diffusion diagrams. *Deep Sea Research and Oceanographic Abstracts*, 18(8), 789–802. [doi:10.1016/0011-7471(71)90046-5](https://doi.org/10.1016/0011-7471(71)90046-5).
- Shchepetkin, A. F., and McWilliams, J. C. (2005). The regional oceanic modeling system (ROMS): a split-explicit, free-surface, topography-following-coordinate oceanic model. *Ocean Modelling*, 9(4), 347–404. [doi:10.1016/j.ocemod.2004.08.002](https://doi.org/10.1016/j.ocemod.2004.08.002).
- Visser, A. W. (1997). Using random walk models to simulate the vertical distribution of particles in a turbulent water column. *Marine Ecology Progress Series*, 158, 275–281. [doi:10.3354/meps158275](https://doi.org/10.3354/meps158275).
