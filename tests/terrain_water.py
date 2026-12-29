"""Run with two terrain_water.cpp executables built at the same scale.
Usage: python3 tests/terrain_water.py build/water/before build/water/after [loops]
Link each against renderer.cpp, blocks.cpp, world.cpp and disk_arena.cpp.
Use the same compiler flags and headers from the corresponding source tree.
"""
import statistics
import subprocess
import sys


def compare(before, after):
    with subprocess.Popen([before, "0"], stdout=subprocess.PIPE) as a, \
         subprocess.Popen([after, "0"], stdout=subprocess.PIPE) as b:
        offset = 0
        mismatch = None
        while True:
            x, y = a.stdout.read(65536), b.stdout.read(65536)
            if not x and not y:
                break
            if x != y and mismatch is None:
                mismatch = offset + next((i for i, pair in enumerate(zip(x, y))
                                          if pair[0] != pair[1]), min(len(x), len(y)))
            offset += len(x)
        if a.wait() or b.wait() or offset not in (46*240*180*6*k*k for k in (1, 2, 4)):
            raise SystemExit("renderer failed")
        if mismatch is not None:
            raise SystemExit(f"first pixel/depth stream difference at byte {mismatch}")
        print(f"46 frames identical ({offset} RGB565 + float32 depth bytes)")


def benchmark(before, after, loops="10"):
    samples = [{}, {}]
    for i in range(7):
        for j in (i % 2, 1 - i % 2):
            result = subprocess.check_output([(before, after)[j], loops], text=True)
            for line in result.splitlines():
                scene, value, _ = line.split()
                samples[j].setdefault(scene, []).append(float(value))
    for scene in ("T1", "T2"):
        a, b = (statistics.median(s[scene]) for s in samples)
        print(f"{scene} median {a:g} -> {b:g} us/frame ({100*(b/a-1):+.2f}%)")


if __name__ == "__main__":
    compare(*sys.argv[1:3])
    benchmark(*sys.argv[1:])
