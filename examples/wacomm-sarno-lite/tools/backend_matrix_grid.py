#!/usr/bin/env python3
"""Draw the rank x thread x GPU views of collected backend-matrix suites from one machine.

Read-only on the suites: the inputs are results.json tables written by `sarno_backend_matrix.py collect`.
All selected suites must come from one machine and one release rate. Every row keeps the speedup over the
serial build of its own suite, S = T_serial / T (dimensionless, T = median solver seconds); the figures
pool rows of several suites, so a tuple measured in two suites is drawn from the suite listed first.
The optional --before table holds the same tuples measured with another revision; the comparison figure
divides the before median by the after median of each tuple present in both ("N× faster after").
Usage: backend_matrix_grid.py --results RESULTS.json[:SUITE[,SUITE...]] ... --output DIR --title NAME
    [--before RESULTS.json[:SUITE,...]] [--before-label TEXT] [--after-label TEXT]
"""
import argparse
import json
import math
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
from sarno_core_sweep import accessible  # noqa: E402

# Validated categorical slots and the blue sequential ramp of the repository figures (light surface).
SERIES = ["#2a78d6", "#eb6834", "#1baf7a", "#eda100"]
RAMP = ["#cde2fb", "#9ec5f4", "#6da7ec", "#3987e5", "#256abf", "#184f95", "#0d366b"]
INK, MUTED, GRID, EMPTY = "#0b0b0b", "#52514e", "#e4e3df", "#f3f2ee"
PROCESSES, THREADS = [1, 2, 4, 8, 16, 32, 64, 128], [1, 2, 4, 8, 16, 32]


def load(specifications):
    rows, rates, hosts = {}, set(), set()
    for specification in specifications:
        path, colon, names = specification.rpartition(":")
        if not colon or "/" in names or len(path) <= 1:
            path, names = specification, ""
        suites = json.loads(Path(path).read_text())["suites"]
        for name in (names.split(",") if names else list(suites)):
            data = suites[name]
            rates.add(data["particles_per_hour"])
            hosts.add(data["host"].split(".")[0][:2])
            for row in data["rows"]:
                key = (row["build"], row["mpi_processes"], row["openmp_threads"], row["gpus"])
                if key not in rows and key != ("serial", 1, 1, 0):
                    rows[key] = dict(row, suite=name, nodes=data.get("nodes", 1))
    if len(rates) != 1:
        raise ValueError(f"suites mix release rates {sorted(rates)}")
    return rows, rates.pop()


def shade(speedup, top):
    """Sequential step for a speedup on a log scale from 1 to top."""
    if speedup <= 1:
        return RAMP[0]
    index = int(len(RAMP) * math.log(speedup) / math.log(max(top, 1.0001)))
    return RAMP[min(max(index, 0), len(RAMP) - 1)]


def figures(rows, rate, output, title, before=None, labels=("before", "after")):
    import matplotlib
    matplotlib.use("Agg")
    import matplotlib.pyplot as plt
    from matplotlib.lines import Line2D
    plt.rcParams.update({"font.size": 9, "axes.edgecolor": MUTED, "axes.labelcolor": INK, "xtick.color": MUTED,
                         "ytick.color": MUTED, "svg.fonttype": "none", "figure.facecolor": "white",
                         "axes.facecolor": "white"})
    paths = []

    def save(figure, name, text, description):
        path = output / name
        figure.savefig(path, format="svg", metadata={"Date": None}, bbox_inches="tight")
        plt.close(figure)
        accessible(path, text, description)
        paths.append(path)

    def tidy(axis):
        axis.grid(True, color=GRID, linewidth=0.6)
        axis.set_axisbelow(True)
        for side in ("top", "right"):
            axis.spines[side].set_visible(False)

    # 1. MPI ranks x OpenMP threads, one panel per GPU count; hybrid builds, pure MPI where n=1 is missing.
    gpus = sorted({g for (_, _, _, g) in rows})
    top = max(r["speedup"] for r in rows.values())
    columns = min(3, len(gpus))
    lines = -(-len(gpus) // columns)
    figure, axes = plt.subplots(lines, columns, figsize=(2.7 * columns + 0.6, 4.3 * lines), squeeze=False)
    for axis in axes.flat[len(gpus):]:
        axis.set_visible(False)
    for axis, g in zip(axes.flat, gpus):
        hybrid = "mpi-omp-cuda" if g else "mpi-omp"
        for i, p in enumerate(PROCESSES):
            for j, n in enumerate(THREADS):
                row = rows.get((hybrid, p, n, g)) or (rows.get(("mpi-cuda" if g else "mpi", p, n, g)) if n == 1 else None)
                feasible = p * n <= 128
                colour = shade(row["speedup"], top) if row else (EMPTY if feasible else "white")
                axis.add_patch(plt.Rectangle((j, i), 0.94, 0.94, facecolor=colour, edgecolor="none"))
                if row:
                    dark = RAMP.index(colour) >= 3
                    axis.text(j + 0.47, i + 0.5, f"{row['speedup']:.0f}" if row["speedup"] >= 10 else f"{row['speedup']:.1f}",
                              ha="center", va="center", fontsize=6.8, color="white" if dark else INK)
                elif feasible:
                    axis.text(j + 0.47, i + 0.5, "–", ha="center", va="center", fontsize=7, color=MUTED)
        axis.set_xlim(0, len(THREADS))
        axis.set_ylim(len(PROCESSES), 0)
        axis.set_xticks([j + 0.47 for j in range(len(THREADS))], THREADS, fontsize=7.5)
        axis.set_yticks([i + 0.47 for i in range(len(PROCESSES))], PROCESSES, fontsize=7.5)
        axis.set_xlabel("OpenMP threads per rank n")
        axis.set_title("CPU only" if g == 0 else f"{g} GPU{'s' if g > 1 else ''} per node", loc="left", fontsize=9)
        for side in axis.spines.values():
            side.set_visible(False)
        axis.tick_params(length=0)
    for line in axes:
        line[0].set_ylabel("MPI ranks p")
    figure.suptitle(f"{title}: solver speedup over the serial build, {rate:,} particles/hour", x=0.02, ha="left",
                    fontsize=10)
    figure.text(0.02, -0.03, "Cell value: S = T_serial / T (×). Darker = faster, log steps from 1× to the maximum. "
                "– = not measured; blank = more than 128 cores (p·n > 128).", fontsize=7.5, color=MUTED)
    figure.tight_layout()
    save(figure, "hybrid-grid.svg", f"Solver speedup by MPI ranks, OpenMP threads, and GPUs, {title}",
         f"Small-multiple heat maps, one per GPU count per node, of solver speedup over the serial build for MPI ranks "
         f"1 to 128 (rows) and OpenMP threads 1 to 32 (columns) on {title} at {rate} particles per hour. Each "
         "measured cell is labelled with its speedup; unmeasured feasible cells show a dash and placements above 128 "
         "cores are blank. Measured computational diagnostic; no confidence intervals.")

    # 2. Speedup against GPUs per node for the fastest one-node tuple of each CUDA family.
    families = (("cuda", "CUDA 1×1"), ("omp-cuda", "OpenMP+CUDA"), ("mpi-cuda", "MPI+CUDA"),
                ("mpi-omp-cuda", "MPI+OpenMP+CUDA"))
    figure, axis = plt.subplots(figsize=(6.4, 3.9))
    handles, ends = [], []
    for (build, name), colour, marker in zip(families, SERIES, "osD^"):
        points = []
        for g in [g for g in gpus if g]:
            candidates = [r for (b, _, _, gg), r in rows.items() if b == build and gg == g and r["nodes"] == 1]
            if candidates:
                points.append((g, max(candidates, key=lambda r: r["speedup"])))
        if not points:
            continue
        axis.plot([g for g, _ in points], [r["speedup"] for _, r in points], "-", marker=marker, color=colour,
                  linewidth=2, markersize=7, markeredgecolor="white", markeredgewidth=1)
        ends.append(points[-1])
        handles.append(Line2D([], [], color=colour, marker=marker, linewidth=2, label=f"{name} (best p×n)"))
    # End labels, moved apart by at least one label height when their points are close
    top_speedup = max([r["speedup"] for _, r in ends] + [1.0])
    placed = []
    for g, r in sorted(ends, key=lambda e: -e[1]["speedup"]):
        y = r["speedup"]
        while any(abs(y - other) < 0.045 * top_speedup for other in placed):
            y -= 0.045 * top_speedup
        placed.append(y)
        axis.annotate(f"{r['mpi_processes']}×{r['openmp_threads']}", (g, r["speedup"]), xytext=(g + 0.12, y),
                      va="center", fontsize=7, color=MUTED)
    axis.set_xticks([g for g in gpus if g])
    axis.set_xlim(0.7, max(gpus) + 0.6)
    axis.set_ylim(bottom=0)
    axis.set_xlabel("GPUs per node g")
    axis.set_ylabel("solver speedup over serial build (×)")
    axis.set_title(f"{title}: fastest one-node tuple of each CUDA build, {rate:,} particles/hour", loc="left",
                   fontsize=9)
    axis.legend(handles=handles, fontsize=7.5, frameon=False, loc="upper left", bbox_to_anchor=(1.0, 1.0))
    tidy(axis)
    save(figure, "gpu-scaling.svg", f"Solver speedup against GPUs per node, {title}",
         f"Lines of the largest one-node solver speedup over the serial build for each CUDA build (CUDA, OpenMP+CUDA, "
         f"MPI+CUDA, MPI+OpenMP+CUDA) against one to four GPUs per node on {title} at {rate} particles per hour; the last point "
         "of each line is labelled with its ranks by threads. Measured computational diagnostic; no confidence intervals.")

    # 3. CPU strong scaling: OpenMP threads, MPI ranks, and the best hybrid split of each core count.
    figure, axis = plt.subplots(figsize=(6.4, 3.9))
    cpu = [r for (b, _, _, g), r in rows.items() if g == 0]
    workers = sorted({r["cpu_workers"] for r in cpu})
    axis.plot(workers, workers, ":", color="#8a8985", linewidth=1.5, label="ideal S = p·n")
    for (build, name), colour, marker in zip((("omp", "OpenMP threads (p = 1)"), ("mpi", "MPI ranks (n = 1)"),
                                              ("mpi-omp", "best MPI×OpenMP split")), SERIES, "osD"):
        points = {}
        for r in cpu:
            if r["build"] == build and (r["cpu_workers"] not in points or r["speedup"] > points[r["cpu_workers"]]["speedup"]):
                points[r["cpu_workers"]] = r
        if not points:
            continue
        x = sorted(points)
        axis.plot(x, [points[w]["speedup"] for w in x], "-", marker=marker, color=colour, linewidth=2, markersize=7,
                  markeredgecolor="white", markeredgewidth=1, label=name)
        if build == "mpi-omp":
            for w in x:
                axis.annotate(f"{points[w]['mpi_processes']}×{points[w]['openmp_threads']}", (w, points[w]["speedup"]),
                              textcoords="offset points", xytext=(0, -13), ha="center", fontsize=6.5, color=MUTED)
    axis.set_xscale("log", base=2)
    axis.set_yscale("log", base=2)
    axis.set_xticks(workers, workers)
    axis.set_xlabel("CPU cores p·n, one thread per core")
    axis.set_ylabel("solver speedup over serial build (×)")
    axis.set_title(f"{title}: CPU strong scaling, {rate:,} particles/hour", loc="left", fontsize=9)
    axis.legend(fontsize=7.5, frameon=False, loc="upper left")
    tidy(axis)
    save(figure, "cpu-scaling.svg", f"CPU strong scaling by decomposition, {title}",
         f"Log-log lines of solver speedup over the serial build against CPU cores for OpenMP threads, MPI ranks, and "
         f"the fastest MPI-by-OpenMP split of each core count on {title} at {rate} particles per hour, with the ideal "
         "line; hybrid points are labelled with ranks by threads. Measured computational diagnostic; no confidence "
         "intervals.")

    # 4. Before/after: tuples measured with both revisions.
    if before:
        common = sorted((k for k in rows if k in before), key=lambda k: (k[0], k[3], k[1], k[2]))
        if common:
            figure, axis = plt.subplots(figsize=(7.0, 0.36 * len(common) + 1.4))
            y = list(range(len(common)))
            old = [before[k]["solver_median"] for k in common]
            new = [rows[k]["solver_median"] for k in common]
            axis.barh([i + 0.2 for i in y], old, height=0.38, color="#8a8985", edgecolor="white", linewidth=1,
                      label=labels[0])
            axis.barh([i - 0.2 for i in y], new, height=0.38, color=SERIES[0], edgecolor="white", linewidth=1,
                      label=labels[1])
            for i, k in zip(y, common):
                axis.text(max(old[i], new[i]) * 1.08, i, f"{old[i] / new[i]:.2f}× faster", va="center", fontsize=7.5,
                          color=MUTED)
            axis.set_yticks(y, [f"{rows[k]['family']} {k[1]}×{k[2]} +{k[3]} GPU" for k in common], fontsize=7.5)
            axis.invert_yaxis()
            axis.set_xscale("log")
            axis.set_xlim(right=max(old + new) * 3)
            axis.set_xlabel("median solver time (s, log scale)")
            axis.set_title(f"{title}: solver time before and after, {rate:,} particles/hour", loc="left", fontsize=9)
            axis.legend(fontsize=7.5, frameon=False, loc="upper center", bbox_to_anchor=(0.45, -0.12), ncol=1)
            axis.grid(True, axis="x", which="both", color=GRID, linewidth=0.6)
            axis.set_axisbelow(True)
            for side in ("top", "right"):
                axis.spines[side].set_visible(False)
            save(figure, "before-after.svg", f"Solver time before and after the change, {title}",
                 f"Paired horizontal bars of median solver time for each CUDA tuple measured with both revisions on "
                 f"{title} at {rate} particles per hour ({labels[0]} in grey, {labels[1]} in blue), log scale, each "
                 "labelled with the ratio of the medians. Measured computational diagnostic; no confidence intervals.")
    return paths


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--results", action="append", required=True, metavar="RESULTS.json[:SUITE,...]")
    parser.add_argument("--before", action="append", default=[], metavar="RESULTS.json[:SUITE,...]")
    parser.add_argument("--before-label", default="before")
    parser.add_argument("--after-label", default="after")
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--title", required=True)
    args = parser.parse_args()
    try:
        rows, rate = load(args.results)
        before = load(args.before)[0] if args.before else None
        args.output.mkdir(parents=True, exist_ok=True)
        paths = figures(rows, rate, args.output, args.title, before, (args.before_label, args.after_label))
        ranked = sorted(rows.values(), key=lambda r: r["solver_median"])
        table = {"schema": "wacomm-backend-matrix-grid-v1", "particles_per_hour": rate,
                 "estimator": "speedup = serial median solver seconds of the row's suite / row median solver seconds",
                 "figures": [p.name for p in paths],
                 "fastest_solver": [{k: r[k] for k in ("build", "mpi_processes", "openmp_threads", "gpus", "nodes",
                                                       "solver_median", "application_median", "speedup", "suite")}
                                    for r in ranked[:10]],
                 "fastest_application": [{k: r[k] for k in ("build", "mpi_processes", "openmp_threads", "gpus", "nodes",
                                                            "solver_median", "application_median", "suite")}
                                         for r in sorted(rows.values(), key=lambda r: r["application_median"])[:10]]}
        (args.output / "grid.json").write_text(json.dumps(table, indent=2) + "\n")
        for r in ranked[:10]:
            print(f"{r['family']} {r['mpi_processes']}×{r['openmp_threads']} g={r['gpus']} nodes={r['nodes']}: "
                  f"solver {r['solver_median']:.3f} s ({r['speedup']:.1f}×), application {r['application_median']:.2f} s")
    except (ValueError, OSError, KeyError) as error:
        parser.exit(2, f"{error}\n")


if __name__ == "__main__":
    main()
