"""Compare two built paint probes on the same selected-deck and reopen sequence."""

import argparse
import csv
from pathlib import Path
from tempfile import TemporaryDirectory

from compare import run


def measure(build, executable, deck, pause_ms, log):
    _, costs = run(build, [executable, str(deck), "reopen", str(pause_ms)], 2, log)
    lines = [line.split() for line in log.read_text().splitlines()]
    phases = {row[1]: list(map(int, row[2:])) for row in lines if row[:1] == ["IDLE"]}
    paints = [int(row[1]) for row in lines if row[:1] == ["PAINT"]]
    if set(phases) != {"selected", "idle", "reopened"} or len(paints) != 2:
        raise ValueError(f"incomplete table lifecycle in {log}")
    return [*paints, *phases["selected"], *phases["idle"], *phases["reopened"], *costs]


if __name__ == "__main__":
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("kc_build", type=Path)
    p.add_argument("keep_probe", type=Path)
    p.add_argument("drop_probe", type=Path)
    p.add_argument("output", type=Path)
    p.add_argument("--rounds", type=int, default=5)
    p.add_argument("--decks", type=int, nargs="+", default=[4, 42])
    p.add_argument("--pause-ms", type=int, default=1250)
    args = p.parse_args()
    if args.rounds < 1 or args.pause_ms < 0:
        p.error("rounds must be positive and pause must be nonnegative")
    arms = [("keep", args.keep_probe.resolve(strict=True)), ("drop", args.drop_probe.resolve(strict=True))]
    with args.output.open("x", newline="") as target, TemporaryDirectory() as temp:
        rows = csv.writer(target)
        phases = ("selected", "idle", "reopened")
        metrics = ("rss_kib", "source_bytes", "resident_bytes", "metadata_us", "context_misses")
        rows.writerow(["round", "deck", "pause_ms", "policy", "first_paint_us", "next_paint_us",
                       *(f"{phase}_{metric}" for phase in phases for metric in metrics),
                       "peak_kib", "user_ms", "system_ms"])
        for i in range(args.rounds):
            for deck in args.decks:
                for name, exe in (reversed(arms) if i % 2 else arms):
                    log = Path(temp) / "paint.log"
                    values = measure(args.kc_build.resolve(), exe, deck, args.pause_ms, log)
                    rows.writerow([i, deck, args.pause_ms, name, *values])
                    target.flush()
