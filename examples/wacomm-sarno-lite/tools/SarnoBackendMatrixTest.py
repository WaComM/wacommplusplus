#!/usr/bin/env python3
import json
import shutil
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from sarno_backend_matrix import INTERVALS, best, launch_command, parse_config, prepare, separate_lines, suite
from backend_matrix_compare import compare, load, split_specification, tuple_label
import backend_matrix_grid


def sample(root, build, p, n, g, label, seconds, application=None, reference=None, runtime=None):
    directory = root / f"{build}_p{p}_n{n}_g{g}" / f"sample-{label}"
    directory.mkdir(parents=True)
    lines = [f"0: Using 1/{runtime or p} processes, each on {n} threads.", "Emitted particles: 10 Total particles: 10"]
    if "cuda" in build:
        lines.append(f"Acceleration: CUDA {g} device(s)")
    lines += [f"Solver interval: start={a:.17g} end={b:.17g} seconds={seconds / 5}" for a, b in zip(INTERVALS[:-1], INTERVALS[1:])]
    lines.append("EVALUATE sec: 0.02")
    if "mpi" in build:
        lines += ["DISTRIBUTE sec: 0.03", "COLLECT sec: 0.04"] * 5
    # The serial build logs the forcing line of a0ea55d, without its parts
    forcing = "FORCING sec: 0.5 max: 0.75"
    if build != "serial":
        forcing += " wait: 0.0625 read: 0.25 normalize: 0.125 boundary: 0.03125 prefetch: 0.015625 background: 0.5"
    lines += [forcing, "SETUP sec: 0.01", "OUTPUT sec: 0.25"] * 6
    lines += ["FLUSH sec: 0.125", f"RUN sec: {seconds + 2}"]
    (directory / "stdout.txt").write_text("\n".join(lines) + "\n")
    (directory / "time.txt").write_text(f"elapsed_seconds={application or seconds + 3} maxrss_kb=1048576\n")
    (directory / "exit.txt").write_text("0\n")
    report = {"equivalence_passed": True, "reference": str(reference or root / "serial_p1_n1_g0" / "sample-warmup")}
    (directory / "validation.json").write_text(json.dumps(report))


def rejected(function):
    try:
        function()
    except ValueError:
        return True
    return False


def machine_comparison(directory):
    # Each machine's fastest application tuple is divided into the reference machine's serial medians per rate.
    def results(name, rate, serial, rows):
        path = directory / f"{name}.json"
        rows = [{"family": f, "mpi_processes": p, "openmp_threads": n, "gpus": g, "solver_median": s,
                 "application_median": a} for f, p, n, g, s, a in rows]
        path.write_text(json.dumps({"suites": {f"{name}-q": {"particles_per_hour": rate, "baseline_solver_seconds":
                                                             serial[0], "baseline_application_seconds": serial[1],
                                                             "rows": rows}}}))
        return path

    reference = results("ref", 100, (20.0, 24.0), [("Serial", 1, 1, 0, 20.0, 24.0), ("OpenMP", 1, 8, 0, 2.5, 4.0)])
    other = results("gpu", 100, (40.0, 44.0), [("OpenMP+CUDA", 1, 4, 1, 0.5, 6.0), ("OpenMP", 1, 8, 0, 4.0, 5.0)])
    entries = load(f"Ref={reference}") + load(f"GPU={other}")
    rows = {r["machine"]: r for r in compare(entries, "Ref")}
    assert rows["Ref"]["solver_factor"] == 8.0 and rows["Ref"]["application_factor"] == 6.0, rows
    # The GPU tuple has the shorter solver but the CPU tuple the shorter application, so the CPU tuple is chosen.
    assert rows["GPU"]["tuple"] == "OpenMP 1×8" and rows["GPU"]["solver_factor"] == 5.0, rows
    assert abs(rows["GPU"]["application_factor"] - 4.8) < 1e-12, rows
    assert "OpenMP+CUDA 1×4 +1 GPU" == tuple_label({"family": "OpenMP+CUDA", "mpi_processes": 1,
                                                     "openmp_threads": 4, "gpus": 1})
    lone = results("lone", 1000, (1.0, 1.0), [("Serial", 1, 1, 0, 1.0, 1.0)])
    assert rejected(lambda: compare(entries + load(f"Lone={lone}"), "Ref")), "rate without reference accepted"
    assert rejected(lambda: compare(entries, "Missing")), "missing reference machine accepted"
    assert rejected(lambda: load(f"Ref={reference}:absent")), "absent suite accepted"
    # A Windows drive colon belongs to the path, not to the suite list
    assert split_specification("W=C:\\r\\x.json") == ("W", "C:\\r\\x.json", "")
    assert split_specification("W=C:\\r\\x.json:a,b") == ("W", "C:\\r\\x.json", "a,b")
    assert split_specification("W=/r/x.json:a") == ("W", "/r/x.json", "a")
    assert split_specification("W=/r/x.json") == ("W", "/r/x.json", "")


def grid_views(directory):
    # The grid pools suites in listed order, keeps each row's own speedup, and refuses mixed release rates.
    def results(name, rate, rows, nodes=1):
        path = directory / f"grid-{name}.json"
        rows = [{"build": b, "family": f, "mpi_processes": p, "openmp_threads": n, "gpus": g, "cpu_workers": p * n,
                 "solver_median": s, "application_median": s + 5, "speedup": 8.0 / s} for b, f, p, n, g, s in rows]
        path.write_text(json.dumps({"suites": {name: {"particles_per_hour": rate, "host": "gn01.e4", "nodes": nodes,
                                                      "rows": [{"build": "serial", "family": "Serial",
                                                                "mpi_processes": 1, "openmp_threads": 1, "gpus": 0,
                                                                "cpu_workers": 1, "solver_median": 8.0,
                                                                "application_median": 13.0, "speedup": 1.0}] + rows}}}))
        return path

    after = results("after", 100, [("cuda", "CUDA", 1, 1, 1, 1.0), ("mpi-omp", "MPI+OpenMP", 2, 2, 0, 2.5)])
    older = results("older", 100, [("cuda", "CUDA", 1, 1, 1, 4.0), ("omp-cuda", "OpenMP+CUDA", 1, 4, 2, 2.0)])
    wide = results("wide", 100, [("mpi-omp-cuda", "MPI+OpenMP+CUDA", 8, 8, 1, 0.5)], nodes=2)
    rows, rate = backend_matrix_grid.load([str(after), str(older), str(wide)])
    assert rate == 100 and ("serial", 1, 1, 0) not in rows, rows
    assert rows["cuda", 1, 1, 1]["solver_median"] == 1.0 and rows["cuda", 1, 1, 1]["suite"] == "after"
    assert rows["omp-cuda", 1, 4, 2]["suite"] == "older" and rows["mpi-omp-cuda", 8, 8, 1]["nodes"] == 2
    assert backend_matrix_grid.load([f"{after}:after"])[0].keys() == {("cuda", 1, 1, 1), ("mpi-omp", 2, 2, 0)}
    other = results("other", 1000, [("cuda", "CUDA", 1, 1, 1, 1.0)])
    assert rejected(lambda: backend_matrix_grid.load([str(after), str(other)])), "mixed release rates accepted"
    assert backend_matrix_grid.shade(1.0, 64) == backend_matrix_grid.RAMP[0]
    assert backend_matrix_grid.shade(64.0, 64) == backend_matrix_grid.RAMP[-1]
    try:
        import matplotlib  # noqa: F401
    except ImportError:
        return
    before, _ = backend_matrix_grid.load([str(older)])
    output = directory / "grid"
    output.mkdir()
    names = [path.name for path in backend_matrix_grid.figures(rows, rate, output, "T", before)]
    assert names == ["hybrid-grid.svg", "gpu-scaling.svg", "cpu-scaling.svg", "before-after.svg"], names
    assert "4.00× faster" in (output / "before-after.svg").read_text()
    # The two-node tuple stays in the grid but not in the one-node GPU scaling lines
    assert "8×8" not in (output / "gpu-scaling.svg").read_text()


def main():
    with tempfile.TemporaryDirectory() as temporary:
        machine_comparison(Path(temporary))
        grid_views(Path(temporary))
        root = Path(temporary) / "suite"
        (root / "provenance").mkdir(parents=True)
        (root / "provenance/particles-per-hour.txt").write_text("100000\n")
        (root / "provenance/suite.json").write_text(json.dumps({"host": "h", "platform": "p", "revision": "r",
                                                                  "working_tree_patch": ""}))
        (root / "serial_p1_n1_g0/sample-warmup").mkdir(parents=True)
        for label, factor in (("1", 1.0), ("2", 1.1), ("3", 0.9)):
            sample(root, "serial", 1, 1, 0, label, 8 * factor)
            sample(root, "mpi-omp", 2, 2, 0, label, 2.5 * factor)
            sample(root, "omp-cuda", 1, 4, 1, label, 1 * factor, application=20)
        result = suite(root)
        rows = {(r["build"], r["mpi_processes"], r["openmp_threads"], r["gpus"]): r for r in result["rows"]}
        hybrid = rows["mpi-omp", 2, 2, 0]
        assert abs(hybrid["speedup"] - 3.2) < 1e-12 and abs(hybrid["cpu_efficiency"] - 0.8) < 1e-12
        assert hybrid["cpu_workers"] == 4 and abs(hybrid["max_rss_kib_median"] - 1048576) < 1e-9
        # Rank-0 distribution and collection are summed over the five intervals; zero without MPI
        assert abs(hybrid["components_median"]["distribute_seconds"] - 0.15) < 1e-12
        assert abs(hybrid["components_median"]["collect_seconds"] - 0.2) < 1e-12
        assert rows["serial", 1, 1, 0]["components_median"]["distribute_seconds"] == 0
        # Run phases are summed over the six forcing windows
        phases = hybrid["components_median"]
        assert abs(phases["forcing_seconds"] - 3) < 1e-12 and abs(phases["forcing_max_seconds"] - 4.5) < 1e-12
        assert abs(phases["setup_seconds"] - 0.06) < 1e-12 and abs(phases["output_seconds"] - 1.5) < 1e-12
        assert phases["flush_seconds"] == 0.125 and abs(phases["run_seconds"] - 4.5) < 1e-12
        assert abs(phases["forcing_wait_seconds"] - 0.375) < 1e-12 and abs(phases["forcing_read_seconds"] - 1.5) < 1e-12
        assert abs(phases["forcing_normalize_seconds"] - 0.75) < 1e-12 and abs(phases["forcing_boundary_seconds"] - 0.1875) < 1e-12
        assert abs(phases["forcing_prefetch_wait_seconds"] - 0.09375) < 1e-12 and abs(phases["forcing_background_seconds"] - 3) < 1e-12
        serial = rows["serial", 1, 1, 0]["components_median"]
        assert abs(serial["forcing_seconds"] - 3) < 1e-12 and serial["forcing_read_seconds"] == 0
        gpu = rows["omp-cuda", 1, 4, 1]
        assert gpu["cpu_efficiency"] is None and abs(gpu["speedup"] - 8) < 1e-12
        # The GPU tuple has the fastest solver but the hybrid CPU tuple has the fastest application.
        assert best(result["rows"], "solver_median") is gpu
        assert best(result["rows"], "solver_median", gpus=False) is hybrid
        assert best(result["rows"], "application_median") is hybrid
        assert [r["build"] for r in result["rows"]] == ["serial", "mpi-omp", "omp-cuda"]
        # Resource tuples a build cannot provide are refused before anything runs.
        for text in ("omp:2:1:0", "mpi:1:2:0", "omp:1:2:1", "unknown:1:1:0", "serial:0:1:0"):
            assert rejected(lambda: parse_config(text)), text
        assert parse_config("mpi-omp-cuda:2:6:1") == ("mpi-omp-cuda", 2, 6, 1)
        assert launch_command("omp", 1, 4, "w", True) == ["w", "wacomm-sarno-lite-6h.json"]
        # A launch prefix runs each process: before the binary, inside mpirun for MPI builds
        numa = ["numactl", "--interleave=all"]
        assert launch_command("omp", 1, 4, "w", True, prefix=numa) == numa + ["w", "wacomm-sarno-lite-6h.json"]
        assert launch_command("mpi", 2, 1, "w", False, prefix=numa)[-4:] == numa + ["w", "wacomm-sarno-lite-6h.json"]
        assert result["io_async"] is False and result["launch_prefix"] == [] and result["io_prefetch"] is False and result["spare_cores"] == 0
        # A prepared suite refuses to resume with other output or launch options
        (root / "provenance/config.json").write_text("{}")
        prepare(root, 100000, root, {})
        assert rejected(lambda: prepare(root, 100000, root, {}, io_async=True))
        assert rejected(lambda: prepare(root, 100000, root, {}, io_prefetch=True))
        assert rejected(lambda: prepare(root, 100000, root, {}, spare_cores=1))
        assert rejected(lambda: prepare(root, 100000, root, {}, launch_prefix=numa))
        bound = launch_command("mpi-omp", 2, 6, "w", True)
        assert bound[:7] == ["mpirun", "-np", "2", "--map-by", "slot:PE=6", "--bind-to", "core"], bound
        assert launch_command("mpi", 2, 1, "w", False)[3:5] == ["--bind-to", "none"]
        spread = launch_command("mpi-omp", 8, 28, "w", True, nodes=4)
        assert spread[3:7] == ["--map-by", "ppr:2:node:PE=28", "--bind-to", "core"], spread
        # A spare core per rank widens the binding, not the thread count
        assert launch_command("mpi-omp", 2, 6, "w", True, spare=1)[3:5] == ["--map-by", "slot:PE=7"]
        assert launch_command("mpi-omp", 8, 13, "w", True, nodes=4, spare=1)[3:5] == ["--map-by", "ppr:2:node:PE=14"]
        assert launch_command("mpi", 2, 1, "w", False, spare=1)[3:5] == ["--bind-to", "none"]
        # Open MPI 5 refuses a binding across packages: such ranks run unbound, placed by node
        assert launch_command("mpi-omp", 1, 32, "w", True, package_cores=16)[3:7] == ["--map-by", "ppr:1:node",
                                                                                       "--bind-to", "none"]
        assert launch_command("mpi-omp", 4, 32, "w", True, nodes=4, package_cores=16)[3:7] == [
            "--map-by", "ppr:1:node", "--bind-to", "none"]
        assert launch_command("mpi-omp", 2, 16, "w", True, package_cores=16)[3:5] == ["--map-by", "slot:PE=16"]
        assert launch_command("mpi-omp", 1, 32, "w", True)[3:5] == ["--map-by", "slot:PE=32"]
        assert launch_command("mpi", 4, 1, "w", False, nodes=2)[3:7] == ["--map-by", "ppr:2:node", "--bind-to", "none"]
        try:
            launch_command("mpi", 3, 1, "w", True, nodes=2)
            raise AssertionError("uneven rank placement accepted")
        except ValueError:
            pass
        # Wrong runtime rank count, wrong reference, and a missing CUDA line all invalidate the only sample.
        sample(root, "mpi", 2, 1, 0, "1", 4, runtime=3)
        assert rejected(lambda: suite(root)), "wrong rank count accepted"
        shutil.rmtree(root / "mpi_p2_n1_g0")
        sample(root, "mpi", 2, 1, 0, "1", 4, reference=root / "elsewhere")
        assert rejected(lambda: suite(root)), "wrong reference accepted"
        shutil.rmtree(root / "mpi_p2_n1_g0")
        sample(root, "cuda", 1, 1, 1, "1", 4)
        text = (root / "cuda_p1_n1_g1/sample-1/stdout.txt").read_text().replace("CUDA 1 device", "CUDA 0 device")
        (root / "cuda_p1_n1_g1/sample-1/stdout.txt").write_text(text)
        assert rejected(lambda: suite(root)), "missing GPU accepted"
        shutil.rmtree(root / "cuda_p1_n1_g1")
        # Another rank's stamped line glued to a value is split off again, before parsing
        sample(root, "cuda", 1, 1, 1, "1", 4)
        path = root / "cuda_p1_n1_g1/sample-1/stdout.txt"
        path.write_text(path.read_text().replace("EVALUATE sec: 0.02\n", "EVALUATE sec: 0.0226-12-02 10:00:00,123 INFO  WaComM - 3: x\n"))
        row = next(r for r in suite(root)["rows"] if r["build"] == "cuda")
        assert abs(row["components_median"]["concentration_seconds"] - 0.02) < 1e-15, row
        assert separate_lines("a 26-12-02 10:00:00,1 b") == "a 26-12-02 10:00:00,1 b"
        # A component that still does not parse rejects the whole sample, not only that value
        path.write_text(path.read_text().replace("SETUP sec: 0.01", "SETUP sec: 0.01-5", 1))
        assert rejected(lambda: suite(root)), "unparseable component accepted"


if __name__ == "__main__":
    main()
