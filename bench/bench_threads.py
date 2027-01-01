#!/usr/bin/env python3
"""Plot the speed of every program in bench/exe with 1 to 4 threads (needs matplotlib).

    bench_threads.py ["Apple M4 Pro"]    the argument names the machine in the plots

Writes encode.png (Silesia corpus, level 6), decode-indexed.png (that corpus compressed by pingz),
decode-bgzip.png (compressed by pingz --bgzf) and decode.png (compressed by the installed gzip, so
without independent blocks or an index) to this folder. Times are the median of 5 runs that read a cached file and write to the null device.

The file name of a program selects its arguments in TOOLS, so new programs must be added there.
pgzip and indexed_gzip are libraries, and need a small program that accepts these arguments.
"""

import gzip
import os
import platform
import statistics
import subprocess
import sys
import time

from bench import CACHE, GRID, INK, MUTED, silesia

FOLDER = os.path.dirname(os.path.abspath(__file__))
EXE = os.path.join(FOLDER, "exe")
THREADS = (1, 2, 3, 4)
RUNS = 5

# Arguments to encode and decode, color, marker. Input is stdin unless {file} is used. Without
# {threads} a tool has one thread; None if it cannot do this.
TOOLS = {
    "pingz": ("-6 -p {threads}", "-d -p {threads}", "#257de0", "o"),
    "pigz": ("-6 -p {threads}", "-d -p {threads}", "#f47230", "s"),
    "libdeflate-gzip": ("-6", "-d", "#00b894", "D"),
    "rapidgzip": ("-z -c --level 6 -P {threads}", "-d -c -P {threads}", "#f2a600", "^"),
    "pgzip": ("-l 6 -p {threads}", "-d -p {threads}", "#ee7fac", "v"),
    "indexed_gzip": (None, "{file}", "#008a17", "P"),
    "bgzip": ("-c -l 6 -@ {threads}", "-d -c -@ {threads}", "#6a4ce2", "h"),
    "pgz": ("-O 6 -j {threads}", None, "#ec4647", "X"),
}


def find_tools():
    """Return {name: path} in the order of TOOLS."""
    paths = {}
    for file in os.listdir(EXE):
        path = os.path.join(EXE, file)
        if not file.startswith(".") and os.path.isfile(path):
            paths[file.removesuffix(".exe")] = path
    unknown = sorted(set(paths) - set(TOOLS))
    if unknown:
        raise SystemExit("Add these programs to TOOLS in %s: %s" % (__file__, ", ".join(unknown)))
    if "pingz" not in paths:
        raise SystemExit("pingz is not in " + EXE)
    return {name: paths[name] for name in TOOLS if name in paths}


def run(command, path, output=subprocess.DEVNULL):
    with open(path, "rb") as source:
        return subprocess.run(command, stdin=source, stdout=output, check=True).stdout


def benchmark(tools, decode, path, original):
    """Return {name: ([MB/s for each number of threads], output size)}."""
    commands, sizes = {}, {}
    for name, exe in tools.items():
        arguments = TOOLS[name][decode]
        if arguments is None:
            continue
        for threads in THREADS if "{threads}" in arguments else THREADS[:1]:
            command = [exe] + [word.format(threads=threads, file=path) for word in arguments.split()]
            output = run(command, path, subprocess.PIPE)
            if (output if decode else gzip.decompress(output)) != original:
                raise SystemExit("Wrong output: " + " ".join(command))
            commands[name, threads] = command
            sizes[name] = len(output)
    times = {key: [] for key in commands}
    for _ in range(RUNS):  # interleaved, so that a busy moment does not affect all runs of one tool
        for key, command in commands.items():
            start = time.perf_counter()
            run(command, path)
            times[key].append(time.perf_counter() - start)
    results = {}
    for (name, threads), seconds in times.items():
        speed = len(original) / 1e6 / statistics.median(seconds)
        results.setdefault(name, ([], sizes[name]))[0].append(speed)
        print("%s %-16s %d threads %6.0f MB/s  (%.3f to %.3f s) %d bytes" % (
            "decode" if decode else "encode", name, threads, speed, min(seconds), max(seconds), sizes[name]), flush=True)
    return results


def plot(results, title, labels, note, path):
    import matplotlib
    matplotlib.use("Agg")
    import matplotlib.pyplot as plt

    figure, axes = plt.subplots(figsize=(8, 4.5), dpi=150)
    for name, (speeds, _) in results.items():
        axes.plot(speeds, THREADS[:len(speeds)], color=TOOLS[name][2], marker=TOOLS[name][3], markersize=8,
                  linewidth=2, markeredgecolor="white", label=labels[name], zorder=3, clip_on=False)
    axes.set_title(title, loc="left", color=INK, fontsize=12)
    axes.set_xlabel("Speed (MB/s)", color=MUTED)
    axes.set_ylabel("Threads", color=MUTED)
    axes.set_yticks(THREADS)
    axes.set_xlim(left=0)
    axes.tick_params(colors=MUTED)
    axes.grid(color=GRID, linewidth=0.8)
    axes.spines[["top", "right"]].set_visible(False)
    axes.spines[["left", "bottom"]].set_color("#c2c2c2")
    axes.legend(frameon=False, labelcolor=MUTED, fontsize=9, loc="center left", bbox_to_anchor=(1, 0.5))
    figure.text(0.01, 0.01, note, color=MUTED, fontsize=8)
    figure.tight_layout(rect=(0, 0.03, 1, 1))
    figure.savefig(path)


def main():
    machine = sys.argv[1] if len(sys.argv) > 1 else "%s %s" % (platform.system(), platform.machine())
    import matplotlib  # fail before the benchmark, not after it
    tools = find_tools()
    data = silesia()
    with open(data, "rb") as file:
        original = file.read()
    note = "Silesia corpus, %.0f MB. %s. Median of %d runs." % (len(original) / 1e6, machine, RUNS)

    results = benchmark(tools, False, data, original)
    labels = {name: "%s (%.1f%%)" % (name, 100 * size / len(original)) for name, (_, size) in results.items()}
    plot(results, "Compression at level 6 (compressed size in brackets)", labels, note, os.path.join(FOLDER, "encode.png"))

    compressed = os.path.join(CACHE, "bench_threads.tmp")
    for command, kind, plot_name in (([tools["pingz"], "-6", "--independent"], "an indexed gzip", "decode-indexed.png"),
                                     ([tools["pingz"], "-6", "--bgzf"], "a BGZF", "decode-bgzip.png"),
                                     (["gzip", "-6"], "an ordinary gzip", "decode.png")):
        with open(compressed, "wb") as file:
            run(command, data, file)
        results = benchmark(tools, True, compressed, original)
        plot(results, "Decompression of %s file" % kind, {name: name for name in results}, note,
             os.path.join(FOLDER, plot_name))
    os.remove(compressed)


if __name__ == "__main__":
    main()
