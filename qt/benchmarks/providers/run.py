"""Run each provider in a fresh private cache and compare premultiplied pixels."""
import argparse
import csv
import hashlib
import json
import os
from pathlib import Path
import subprocess

import numpy as np


PROVIDERS = ("rasterflow", "qtsvg", "qtsvg-last", "ksvg", "kgame", "resvg")
DECKS = (0, 4, 9, 11, 23, 28, 40, 42)


def measure(exe, folder, provider, asset, trace):
    folder.mkdir(parents=True)
    path = folder / "trace.json"
    path.write_text(json.dumps(trace))
    env = dict(os.environ, QT_QPA_PLATFORM="offscreen", QT_SCALE_FACTOR="1")
    for name in ("CACHE", "CONFIG", "DATA", "STATE"):
        env[f"XDG_{name}_HOME"] = str(folder / name.lower())
    result = subprocess.run([exe, provider, asset, path], cwd=folder,
                            capture_output=True, text=True, env=env, timeout=120)
    (folder / "stderr").write_text(result.stderr)
    result.check_returncode()
    data = json.loads(result.stdout)
    (folder / "measurements.json").write_text(result.stdout)
    return data


def run(exe, output, rounds):
    workspace = Path(__file__).resolve().parents[4]
    assets = [workspace / f"kcuckoounter/assets/sets/cards/cards_{deck}.svg" for deck in DECKS]
    assets.append(workspace / "yodau/assets/brand/bug.svg")
    output.mkdir(parents=True, exist_ok=False)
    with ((output / "samples.csv").open("w", newline="") as stream,
          (output / "unsupported.csv").open("w", newline="") as failures):
        rejected = csv.writer(failures)
        rejected.writerow(("asset", "source_sha256", "round", "provider", "element", "error"))
        writer = csv.writer(stream)
        writer.writerow("asset,source_sha256,round,provider,step,element,width,height,prep_us,"
                        "request_us,rss_kib,peak_kib,after_destroy_kib,different_pixels,"
                        "max_channel_delta,abs_channel_error".split(","))
        for asset in assets:
            digest = hashlib.sha256(asset.read_bytes()).hexdigest()
            brand = asset.stem == "bug"
            ids = [""] * 5 if brand else ["club_1", "king_club", "king_club", "club_1", "club_1"]
            # Same ordered demand: first reveal, second reveal, repeat, revisit, resize.
            requests = [dict(id=key, w=144 if i == 4 else 72, h=216 if i == 4 else 108)
                        for i, key in enumerate(ids)]
            for trial in range(rounds):
                run_dir = output / asset.stem / str(trial)
                # Rasterflow may return a larger master. Competing renderers
                # must produce those exact pixels at the same physical size.
                baseline = None
                order = list(PROVIDERS[1:])
                offset = trial % len(order)
                for provider in ["rasterflow", *order[offset:], *order[:offset]]:
                    if brand and provider == "kgame":
                        continue  # A whole document has no named sprite.
                    trace = requests if baseline is None else baseline["rows"]
                    folder = run_dir / provider
                    try:
                        data = measure(exe, folder, provider, asset, trace)
                    except subprocess.CalledProcessError as error:
                        # Preserve a real unsupported element as negative evidence.
                        # Crashes, blank frames and unexpected failures fail the run.
                        if (provider != "resvg" or error.returncode != 1
                                or "resvg missing node" not in error.stderr):
                            raise
                        step = len(list(folder.glob("frame-*.raw")))
                        rejected.writerow((asset.stem, digest, trial, provider,
                                           ids[step], error.stderr.strip()))
                        failures.flush()
                        continue
                    if baseline is None:
                        baseline = data
                    if len(data["rows"]) != len(ids):
                        raise ValueError(f"missing samples in {folder}")
                    for i, row in enumerate(data["rows"]):
                        expected = baseline["rows"][i]
                        dims = ("id", "w", "h")
                        if any(row[k] != expected[k] for k in dims) or row["id"] != ids[i]:
                            raise ValueError(f"mismatched frame {folder} {i}")
                        def pixels(which):
                            path = run_dir / which / f"frame-{i}.raw"
                            return np.fromfile(path, dtype=np.uint8).reshape(row["h"], row["w"], 4)
                        actual = pixels(provider)
                        if not actual.any():
                            raise ValueError(f"blank frame {folder} {i}")
                        delta = np.abs(actual.astype(np.int16) - pixels("rasterflow"))
                        writer.writerow([asset.stem, digest, trial, provider, i, row["id"],
                                         row["w"], row["h"], row["prep_us"], row["request_us"],
                                         row["rss_kib"], data["peak_kib"], data["after_destroy_kib"],
                                         np.any(delta, axis=2).sum(), delta.max(), delta.sum()])
                    stream.flush()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("exe", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("--rounds", type=int, default=3)
    args = parser.parse_args()
    if args.rounds < 1:
        parser.error("--rounds must be positive")
    run(args.exe.resolve(), args.output.resolve(), args.rounds)
