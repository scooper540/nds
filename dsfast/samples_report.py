#!/usr/bin/env python3
"""Where DraStic's CPU time goes, from libdsfast's sampling profiler (X39 build).

On the console: export DSFAST_SAMPLE=1 in launch.sh, play, quit the game. Copy
samples.bin and samples_maps.txt (next to launch.sh) to this PC, then:

    ./samples_report.py samples.bin samples_maps.txt

One sample per ms of CPU time (any thread), from frame 300 on.
"""
import bisect
import collections
import os
import struct
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
NDS = os.path.abspath(os.path.join(HERE, ".."))                 # this repository
TOP = os.path.abspath(os.path.join(NDS, "..", ".."))            # the CFW tree (sysroot, project/nds-x39)
NM = os.environ.get("NM", os.path.join(TOP, "sysroot", "bin", "arm-linux-gnueabihf-nm"))
# unstripped copies of what runs on the console
LOCAL = {
    "drastic": [os.path.join(NDS, "drastic", "drastic")],
    "libSDL2-2.0.so.0": [os.path.join(NDS, "sdl2", "build", ".libs", "libSDL2-2.0.so.0")],
    "libdsfast.so": [os.path.join(HERE, "libdsfast.so")],
}
SEARCH = [os.path.join(TOP, "project", "nds-x39", "deps", "lib"),
          os.path.join(TOP, "sysroot", "lib"), os.path.join(TOP, "sysroot", "usr", "lib"),
          os.path.join(TOP, "sysroot", "lib", "arm-linux-gnueabihf"),
          os.path.join(TOP, "sysroot", "usr", "lib", "arm-linux-gnueabihf")]


def local_file(path):
    base = os.path.basename(path)
    for c in LOCAL.get(base, []):
        if os.path.exists(c):
            return c
    for d in SEARCH:
        c = os.path.join(d, base)
        if os.path.exists(c):
            return c
    return None


_syms = {}


def symbols(f):
    if f not in _syms:
        out = []
        for opt in ([], ["-D"]):
            try:
                r = subprocess.run([NM, "-n", "--defined-only"] + opt + [f], capture_output=True, text=True)
            except OSError:
                break
            for line in r.stdout.splitlines():
                p = line.split()
                if len(p) == 3 and p[1] in "tTwW":
                    out.append((int(p[0], 16), p[2]))
            if out:
                break
        out.sort()
        _syms[f] = ([a for a, _ in out], [n for _, n in out])
    return _syms[f]


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    data = open(sys.argv[1], "rb").read()
    n = struct.unpack_from("<I", data, 0)[0]
    n = min(n, (len(data) - 4) // 12)
    samples = [struct.unpack_from("<3I", data, 4 + 12 * i) for i in range(n)]
    maps, comm = [], {}
    for line in open(sys.argv[2], errors="replace"):
        if line.startswith("TID "):
            p = line.split(None, 2)
            comm[int(p[1])] = p[2].strip() if len(p) > 2 else "?"
            continue
        p = line.split()
        if len(p) >= 6 and "x" in p[1]:
            lo, hi = (int(x, 16) for x in p[0].split("-"))
            maps.append((lo, hi, int(p[2], 16), p[5]))
    maps.sort()
    starts = [m[0] for m in maps]

    def where(pc):
        i = bisect.bisect_right(starts, pc) - 1
        if i < 0 or pc >= maps[i][1]:
            return "?", "[jit/anon]"
        lo, hi, off, path = maps[i]
        base = os.path.basename(path)
        f = local_file(path)
        if not f:
            return base, base
        addr = pc if base == "drastic" else pc - lo + off
        a, nm = symbols(f)
        j = bisect.bisect_right(a, addr) - 1
        return base, (nm[j] if j >= 0 else "?")

    by_thread = collections.Counter()
    by_func = collections.Counter()
    by_lib = collections.Counter()
    per_thread_func = collections.defaultdict(collections.Counter)
    for pc, lr, tid in samples:
        lib, fn = where(pc)
        t = "%d %s" % (tid, comm.get(tid, "?"))
        by_thread[t] += 1
        by_lib[lib] += 1
        by_func[lib + ":" + fn] += 1
        per_thread_func[t][lib + ":" + fn] += 1
    total = float(len(samples)) or 1.0
    print("%d samples (~%.1f s of CPU time)\n" % (len(samples), len(samples) / 1000.0))
    print("== threads")
    for t, c in by_thread.most_common():
        print("%6.1f%%  %s" % (100 * c / total, t))
    print("\n== libraries")
    for l, c in by_lib.most_common(12):
        print("%6.1f%%  %s" % (100 * c / total, l))
    print("\n== functions")
    for f, c in by_func.most_common(40):
        print("%6.1f%%  %s" % (100 * c / total, f))
    for t, _ in by_thread.most_common(6):
        print("\n== top of thread %s" % t)
        for f, c in per_thread_func[t].most_common(12):
            print("%6.1f%%  %s" % (100 * c / total, f))


if __name__ == "__main__":
    main()
