"""Run matched storage configurations and retain every sample as JSON."""
import argparse
import json
from pathlib import Path
import platform
import statistics
import subprocess


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("binary", type=Path)
    parser.add_argument("--keys", type=int, default=100000)
    parser.add_argument("--runs", type=int, default=5)
    parser.add_argument("--output", type=Path, default=Path("runs.json"))
    args = parser.parse_args()
    if args.runs <= 0 or args.keys < 100:
        parser.error("Use at least one run and 100 keys")

    configs = [("default", []), ("no_bloom", ["--no-bloom"]), ("no_cache", ["--no-cache"])]
    samples = []
    for run in range(args.runs):
        # Rotate the starting configuration so the same one isn't always first.
        for i in range(len(configs)):
            name, flags = configs[(i + run) % len(configs)]
            command = [str(args.binary.resolve()), str(args.keys), "--json", *flags]
            report = json.loads(subprocess.check_output(command))
            if len(report["workloads"]) != 6:
                raise ValueError("Incomplete benchmark")
            samples.append(dict(run=run + 1, config=name, **report))
            print(f"{run + 1}/{args.runs}  {name}", flush=True)

    data = dict(system=platform.system(), arch=platform.machine(), samples=samples)
    args.output.write_text(json.dumps(data, indent=2) + "\n", encoding="utf-8")

    print("\nMedian ops/s")
    print(f"{'Workload':<23}" + "".join(f"{name:>14}" for name, _ in configs))
    for i, workload in enumerate(samples[0]["workloads"]):
        print(f"{workload['name']:<23}", end="")
        for name, _ in configs:
            rates = [r["workloads"][i]["ops_per_sec"] for r in samples if r["config"] == name]
            print(f"{statistics.median(rates):>14,.0f}", end="")
        print()


if __name__ == "__main__":
    main()
