#!/usr/bin/env python3
"""Compare the speed and compression of pingz with other tools.

    bench.py build/pingz                              Silesia corpus, downloaded once to ~/.cache/pingz
    bench.py build/pingz --data scan.nii              any other file
    bench.py build/pingz --pigz "pigz zlib-ng=/path"  add another pigz build (repeatable)
    bench.py --plot results.json                      only redraw the charts (needs matplotlib)

Tools that are not installed are skipped. Times are the fastest of several runs that read a cached
file and write to the null device.
"""

import argparse
import hashlib
import json
import os
import platform
import shutil
import subprocess
import tarfile
import time
import urllib.request
import zipfile

SILESIA_URL = "https://mattmahoney.net/dc/silesia.zip"
SILESIA_SHA256 = "7d1dd71bfecda66a0ca30d863ed031809f67ecf12717a60fe72c1cc39e28434e"
CACHE = os.path.join(os.path.expanduser("~"), ".cache", "pingz")


def silesia():
    """Return the path of silesia.tar, creating it if needed."""
    tar_path = os.path.join(CACHE, "silesia.tar")
    if os.path.exists(tar_path):
        return tar_path
    os.makedirs(CACHE, exist_ok=True)
    zip_path = os.path.join(CACHE, "silesia.zip")
    urllib.request.urlretrieve(SILESIA_URL, zip_path)
    with open(zip_path, "rb") as file:
        if hashlib.sha256(file.read()).hexdigest() != SILESIA_SHA256:
            raise SystemExit("silesia.zip: checksum mismatch")
    with zipfile.ZipFile(zip_path) as archive, tarfile.open(tar_path + ".part", "w") as tar:
        for name in sorted(archive.namelist()):
            info = tarfile.TarInfo(name)
            info.size = archive.getinfo(name).file_size
            tar.addfile(info, archive.open(name))
    os.replace(tar_path + ".part", tar_path)
    os.remove(zip_path)
    return tar_path


def measure(command, path, runs):
    """Return the fastest time in seconds. Slow commands are repeated less often."""
    times = []
    while len(times) < runs and sum(times) < 2:
        with open(path, "rb") as source:
            start = time.perf_counter()
            subprocess.run(command, stdin=source, stdout=subprocess.DEVNULL, check=True)
            times.append(time.perf_counter() - start)
    return min(times)


def output_size(command, path, output):
    with open(path, "rb") as source, open(output, "wb") as dest:
        subprocess.run(command, stdin=source, stdout=dest, check=True)
    return os.path.getsize(output)


def benchmark(args):
    cores = os.cpu_count()
    data = args.data or silesia()
    size = os.path.getsize(data)
    temp = os.path.join(CACHE, "bench.tmp")
    os.makedirs(CACHE, exist_ok=True)
    pigz = dict(item.split("=", 1) for item in args.pigz)
    if shutil.which("pigz"):
        pigz = {"pigz": "pigz", **pigz}
    rows = []

    def add(kind, tool, command, path, **extra):
        row = {"kind": kind, "tool": tool, **extra}
        if kind == "levels":
            row["size"] = output_size(command, path, temp)
        row["seconds"] = measure(command, path, args.runs)
        rows.append(row)
        print("%-10s %-20s %-22s %7.3f s %s" % (kind, tool, extra, row["seconds"], row.get("size", "")), flush=True)

    # Speed against size, all cores
    parallel = {"pingz": [args.pingz], "pingz --no-index": [args.pingz, "--no-index"]}
    parallel.update({name: [path] for name, path in pigz.items()})
    for tool, command in parallel.items():
        for level in range(1, 10):
            add("levels", tool, command + ["-%d" % level, "-p", str(cores)], data, level=level)
    if shutil.which("libdeflate-gzip"):
        for level in (1, 6, 9):
            add("levels", "libdeflate (1 thread)", ["libdeflate-gzip", "-c", "-%d" % level], data, level=level)
    if shutil.which("zstd"):
        for level in (1, 3, 6, 9, 12):
            add("levels", "zstd", ["zstd", "-qc", "-T0", "-%d" % level], data, level=level)

    # Speed against threads
    for tool, command in parallel.items():
        for threads in sorted({1, 2, 4, 8, cores} | {n for n in (6, 10, 16, 32, 64) if n < cores}):
            add("threads", tool, command + ["-6", "-p", str(threads)], data, threads=threads)

    # Decompression of the same two files by every tool
    decompressors = {"pingz": [args.pingz, "-d"], **{name: [path, "-dc"] for name, path in pigz.items()}}
    for tool in ("libdeflate-gzip", "rapidgzip"):
        if shutil.which(tool):
            decompressors[tool] = [tool, "-dc"]
    for source, command in (("pingz", [args.pingz]), *list({"pigz": [path] for path in pigz.values()}.items())[:1]):
        compressed = os.path.join(CACHE, "bench.gz")
        output_size(command, data, compressed)
        for tool, decompress in decompressors.items():
            add("decompress", tool, decompress, compressed, source=source)
        os.remove(compressed)
    os.remove(temp)

    results = {"data": os.path.basename(data), "size": size, "cores": cores, "machine": args.machine, "rows": rows}
    with open(args.output, "w") as file:
        json.dump(results, file, indent=1)
    return results


def points(results, tool):
    return [row for row in results["rows"] if row["kind"] == "levels" and row["tool"] == tool]


def time_at_size(curve, size):
    """Interpolate the time that a tool needs to reach a size that lies between two of its levels."""
    curve = sorted(curve, key=lambda row: row["size"])
    for small, large in zip(curve, curve[1:]):
        if small["size"] <= size <= large["size"]:
            part = (size - small["size"]) / max(1, large["size"] - small["size"])
            return small["seconds"] + part * (large["seconds"] - small["seconds"])
    return None


def matches(first, second):
    """True if first is as small and as fast as second. The margins (0.1% and 5%) are within noise."""
    return first["size"] <= second["size"] * 1.001 and first["seconds"] <= second["seconds"] * 1.05


def report(results):
    """Levels are not equivalent between tools, so compare only at matching output size."""
    default = points(results, "pingz")
    ours = default + points(results, "pingz --no-index")
    for tool in sorted({row["tool"] for row in results["rows"] if row["tool"].startswith("pigz")}):
        unmatched = [row for row in points(results, tool) if not any(matches(our, row) for our in ours)]
        print("\n%s levels that no pingz setting matches in both size and speed: %s" %
              (tool, ", ".join("-%d" % row["level"] for row in unmatched) or "none"))
        for our in default:
            theirs = points(results, tool)
            seconds = time_at_size(theirs, our["size"])
            if seconds:
                verdict = "%.2f times the speed" % (seconds / our["seconds"])
            elif our["size"] < min(row["size"] for row in theirs):
                verdict = "smaller than any level of " + tool
            else:
                verdict = "larger than any level of " + tool
            print("  pingz -%d (%.2f MB): %s" % (our["level"], our["size"] / 1e6, verdict))


COLORS = ["#257de0", "#f47230", "#00b894", "#f2a600"]
CONTEXT = {"zstd": "--", "libdeflate (1 thread)": ":"}
INK, MUTED, GRID = "#191919", "#666666", "#e7e7e7"


def plot(results, prefix):
    import matplotlib
    matplotlib.use("Agg")
    import matplotlib.pyplot as plt

    megabytes = results["size"] / 1e6
    # --no-index almost overlaps the default, so it is only in the printed results
    tools = list(dict.fromkeys(row["tool"] for row in results["rows"]
                               if row["kind"] == "levels" and row["tool"] != "pingz --no-index"))
    colors = dict(zip([tool for tool in tools if tool not in CONTEXT], COLORS))

    def chart(kind, x_of, y_of, title, xlabel, ylabel, name):
        figure, axes = plt.subplots(figsize=(8, 5), dpi=150)
        for tool in tools:
            rows = [row for row in results["rows"] if row["kind"] == kind and row["tool"] == tool]
            if not rows:
                continue
            axes.plot([x_of(row) for row in rows], [y_of(row) for row in rows], CONTEXT.get(tool, "-"),
                      color=colors.get(tool, "#9c9c9c"), marker="o", markersize=6, linewidth=2,
                      markeredgecolor="white", label=tool, zorder=2 if tool in CONTEXT else 3)
            if kind == "levels" and tool in ("pingz", "pigz"): # other builds overlap these
                for row in (rows[0], rows[5], rows[-1]):
                    axes.annotate("-%d" % row["level"], (x_of(row), y_of(row)), xytext=(5, 6),
                                  textcoords="offset points", fontsize=8, color=INK)
        axes.set_title(title, loc="left", color=INK, fontsize=12)
        axes.set_xlabel(xlabel, color=MUTED)
        axes.set_ylabel(ylabel, color=MUTED)
        axes.tick_params(colors=MUTED)
        axes.grid(color=GRID, linewidth=0.8)
        axes.spines[["top", "right"]].set_visible(False)
        axes.spines[["left", "bottom"]].set_color("#c2c2c2")
        axes.legend(frameon=False, labelcolor=MUTED, fontsize=9)
        figure.text(0.01, 0.01, "%s, %.0f MB. %s, %d threads." % (results["data"], megabytes, results["machine"],
                    results["cores"]), color=MUTED, fontsize=8)
        figure.tight_layout(rect=(0, 0.03, 1, 1))
        if kind == "levels":
            axes.set_xscale("log")
            axes.xaxis.set_major_formatter(matplotlib.ticker.StrMethodFormatter("{x:g}"))
        else:
            axes.set_ylim(bottom=0)
        figure.savefig(name)
        plt.close(figure)

    chart("levels", lambda row: megabytes / row["seconds"], lambda row: 100 * row["size"] / results["size"],
          "Compression: lower and further right is better", "Speed (MB/s, log scale)",
          "Compressed size (% of original)", prefix + "_levels.png")
    chart("threads", lambda row: row["threads"], lambda row: megabytes / row["seconds"],
          "Compression speed at -6 (sizes differ slightly between tools)", "Threads", "Speed (MB/s)",
          prefix + "_threads.png")


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("pingz", nargs="?")
    parser.add_argument("--data", help="file to compress instead of the Silesia corpus")
    parser.add_argument("--pigz", action="append", default=[], metavar="NAME=PATH")
    parser.add_argument("--runs", type=int, default=3)
    parser.add_argument("--machine", default="%s %s" % (platform.system(), platform.machine()))
    parser.add_argument("--output", default="results.json")
    parser.add_argument("--plot", metavar="JSON")
    args = parser.parse_args()

    if args.plot:
        with open(args.plot) as file:
            results = json.load(file)
    elif args.pingz:
        args.pingz = os.path.abspath(args.pingz)
        results = benchmark(args)
    else:
        parser.error("the path of pingz is required")
    report(results)
    try:
        plot(results, os.path.splitext(args.plot or args.output)[0])
    except ImportError:
        print("\nmatplotlib is not installed: no charts")


if __name__ == "__main__":
    main()
