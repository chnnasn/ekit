"""Run fresh-process Boids matrices; archive output before analyzing it."""
import argparse
from pathlib import Path
import subprocess

parser = argparse.ArgumentParser()
parser.add_argument("binary_directory", type=Path)
parser.add_argument("--threads", default="1,2,3,4,24")
parser.add_argument("--tag", default="")
parser.add_argument("--output", type=Path, default=Path(__file__).resolve().parent / "boids_retest_raw",
                    help="Directory for this run's raw data")
parser.add_argument("--compare", action="store_true", help="Also collect the 4 x 4 EnTT comparison")
args = parser.parse_args()
out = args.output
out.mkdir(parents=True, exist_ok=True)
options = ["--boids", "200,500,1000,2000,5000,10000", "--threads", args.threads,
           "--steps", "120", "--warmup", "20", "--seed", "20260810",
           "--width", "800", "--height", "600"]


def save_output(path, output):
    lines = (line.rstrip() for line in output.splitlines())
    path.write_bytes(("\n".join(lines).rstrip() + "\n").encode("utf-8"))


for run in range(6):
    modes = ["scheduler", "parallel"] if run % 2 == 0 else ["parallel", "scheduler"]
    for mode in modes:
        exe = "ekit_boids_bench" + ("_parallel" if mode == "parallel" else "") + ".exe"
        print(f"Starting round {run}: {mode}", flush=True)
        result = subprocess.run([str(args.binary_directory.resolve() / exe), *options],
                                capture_output=True, text=True, check=True)
        save_output(out / f"{mode}_{run}{args.tag}.txt", result.stdout)
        if "DIFF" in result.stdout:
            raise RuntimeError(f"State checksum mismatch in {mode} round {run}")
        print(f"Finished round {run}: {mode}", flush=True)
    if args.compare:
        print(f"Starting round {run}: EnTT comparison", flush=True)
        result = subprocess.run([str(args.binary_directory.resolve() / "ekit_entt_compare.exe"),
                                 "--boids", "200,1000,5000,10000", "--threads", "1,2,3,4",
                                 "--steps", "30", "--warmup", "10", "--seed", "20260810",
                                 "--width", "800", "--height", "600"],
                                capture_output=True, text=True, check=True)
        save_output(out / f"entt_{run}{args.tag}.txt", result.stdout)
        if result.stdout.count(": YES  (sum=") != 2:
            raise RuntimeError(f"Unexpected comparison checksum in round {run}")
