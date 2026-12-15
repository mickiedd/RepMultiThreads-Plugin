"""Validate and summarize one complete Tests/Benchmark.ps1 output directory."""

import argparse
import csv
import json
import math
from pathlib import Path
from statistics import median


CLIENTS = 5
CLIENT_LATENCY = "property_p50_ms property_p95_ms rpc_p50_ms rpc_p95_ms".split()
SERVER = ("echo_p50_ms echo_p95_ms elapsed_s frames fps world_mean_ms world_p95_ms "
          "flush_mean_ms flush_p95_ms process_cpu_pct game_thread_cpu_pct "
          "primary_bytes primary_packets secondary_bytes secondary_packets "
          "process_mcycles_s game_thread_mcycles_s").split()
COUNTS = "updates events stamp_offered observed rpcs echoes".split()
MEASURES = CLIENT_LATENCY + SERVER + ["bytes", "packets", "kB_s", "packets_s"]


def require(condition, message):
    if not condition:
        raise ValueError(message)


def read_peer(path, phases, server=False):
    fields = ["echoes"] + SERVER if server else ["observed", "rpcs"] + CLIENT_LATENCY
    with path.open(encoding="utf-8-sig", newline="") as source:
        reader = csv.DictReader(source, strict=True)
        header = reader.fieldnames or []
        missing = (set(phases[0]) | set(fields)) - set(header)
        require(not missing and len(header) == len(set(header)), f"{path} missing {missing} or duplicate headers")
        rows = list(reader)
    require(len(rows) == len(phases), f"{path} expected {len(phases)} rows, found {len(rows)}")
    result = []
    for raw, expected in zip(rows, phases):
        where = f"{path} phase {expected['phase']}"
        require(None not in raw and None not in raw.values(), f"{where} malformed CSV row")
        for name, value in expected.items():
            require(raw[name] == str(value), f"{where} expected {name}={value}, found {raw[name]}")
        row = {}
        for name in fields:
            try:
                number = float if name.endswith(("_ms", "_pct", "_s")) or name == "fps" else int
                value = number(raw[name])
            except ValueError as error:
                raise ValueError(f"{where} invalid {name}={raw[name]}") from error
            require(math.isfinite(value) and value >= 0, f"{where} invalid {name}={value}")
            row[name] = value
        for name in ("echo",) if server else ("rpc", "property"):
            require(row[name + "_p50_ms"] <= row[name + "_p95_ms"], f"{where} inverted {name} percentiles")
        if server:
            require(row["echoes"] == CLIENTS * expected["events"], f"{where} incorrect echo count")
            for key in ("elapsed_s", "frames", "fps", "primary_bytes", "primary_packets",
                        "process_mcycles_s", "game_thread_mcycles_s"):
                require(row[key] > 0, f"{where} missing {key}")
            for key in ("secondary_bytes", "secondary_packets"):
                require((row[key] > 0) == (expected["mode"] != "Native"), f"{where} unexpected {key}={row[key]}")
        else:
            require(row["rpcs"] == expected["events"], f"{where} incorrect RPC count")
            require(0 < row["observed"] <= expected["updates"], f"{where} invalid stamp count")
        result.append(row)
    return result


def read_run(folder, pair, mode, loads, hz, seconds):
    require(not (folder / "fail.flag").exists(), f"{folder} contains fail.flag")
    require((folder / "pass.flag").is_file(), f"{folder} missing pass.flag")
    steps = hz * seconds
    phases = [dict(mode=mode, phase=i, actors=n, hz=hz, updates=steps * n, events=steps * ((n + 19) // 20))
              for i, n in enumerate(loads, 1)]
    server = read_peer(folder / "server.csv", phases, server=True)
    clients = [read_peer(folder / f"client{i}.csv", phases) for i in range(1, CLIENTS + 1)]
    for phase, sender, peers in zip(phases, server, zip(*clients)):
        offered = phase["updates"] * CLIENTS
        observed = sum(peer["observed"] for peer in peers)
        total = sender["primary_bytes"] + sender["secondary_bytes"]
        packets = sender["primary_packets"] + sender["secondary_packets"]
        elapsed = sender["elapsed_s"]
        yield dict(pair=pair, phase=phase["phase"], mode=mode, actors=phase["actors"], hz=hz,
                   samples=1, updates=phase["updates"], events=phase["events"],
                   stamp_offered=offered, observed=observed, stamp_pct=100 * observed / offered,
                   rpcs=sum(peer["rpcs"] for peer in peers), echoes=sender["echoes"],
                   **{key: median(peer[key] for peer in peers) for key in CLIENT_LATENCY},
                   **{key: sender[key] for key in SERVER},
                   bytes=total, packets=packets, kB_s=total / (1000 * elapsed), packets_s=packets / elapsed)


def summarize(runs):
    groups = {}
    for row in runs:
        groups.setdefault((row["mode"], row["actors"], row["hz"]), []).append(row)
    for (mode, actors, hz), rows in groups.items():
        row = dict(mode=mode, actors=actors, hz=hz, samples=len(rows))
        row.update({key: sum(item[key] for item in rows) for key in COUNTS})
        row["stamp_pct"] = 100 * row["observed"] / row["stamp_offered"]
        row.update({key: median(item[key] for item in rows) for key in MEASURES})
        yield row


def write_csv(path, rows):
    with path.open("w", encoding="utf-8", newline="") as output:
        writer = csv.DictWriter(output, fieldnames=list(rows[0]))
        writer.writeheader()
        for row in rows:
            writer.writerow({k: round(v, 6) if isinstance(v, float) else v for k, v in row.items()})


def report(config, rows, folders):
    lines = [
        "# Unreal Engine 5.8 replication benchmark", "",
        f"One headless dedicated server and five clients shared a Windows host over loopback. "
        f"Each phase used a two-second warmup followed by {config['Seconds']} seconds at a target of "
        f"{config['Hz']} updates/s per actor. Server and client frame caps were 30 and 60 FPS.", "",
        f"Verified all {len(folders)} scheduled runs. All five clients received every "
        "expected reliable multicast and the server received every corresponding echo.", "",
        "[System and settings](system.json) · [Individual phases](runs.csv) · [Grouped metrics](summary.csv)", "",
        "## Delivery and callback latency", "",
        "| Mode | Actors | Phases | Stamps observed | Stamp p50 / p95 ms | RPC p50 / p95 ms | Echo p95 ms |",
        "|---|---:|---:|---:|---:|---:|---:|",
    ]
    for row in rows:
        lines.append(("| {mode} | {actors} | {samples} | {stamp_pct:.2f}% | {property_p50_ms:.2f} / "
                      "{property_p95_ms:.2f} | {rpc_p50_ms:.2f} / {rpc_p95_ms:.2f} | {echo_p95_ms:.2f} |").format(**row))
    lines += ["", "## Server timing and traffic", "",
              "| Mode | Actors | FPS | World mean / p95 ms | Flush mean / p95 ms | CPU % | Game thread % | Process / game thread Mcycles/s | kB/s | Packets/s |",
              "|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|"]
    for row in rows:
        lines.append(("| {mode} | {actors} | {fps:.2f} | {world_mean_ms:.3f} / {world_p95_ms:.3f} | "
                      "{flush_mean_ms:.3f} / {flush_p95_ms:.3f} | {process_cpu_pct:.2f} | "
                      "{game_thread_cpu_pct:.2f} | {process_mcycles_s:.2f} / {game_thread_mcycles_s:.2f} | "
                      "{kB_s:.2f} | {packets_s:.2f} |").format(**row))
    lines += [
        "", "## Method and limits", "",
        "- Native uses Unreal's IP driver. Workers and WorkersTick use eight replication workers with pending tick intervals of 0.1 s and 0 s respectively. Each mode starts fresh processes. Even pairs reverse the order.",
        "- Each step updates four fields on every actor and emits one reliable multicast per group of up to 20 actors. Stamps observed counts unique property callbacks across all clients divided by offered updates across all clients. Intermediate states can coalesce.",
        "- Latency runs from the server's step timestamp to the game-thread callback or returning echo. It includes scheduling and processing. Only observed stamps contribute. Client p50 and p95 values are medians of the five client percentiles. Echo percentiles cover all responses on the server.",
        "- Summary counts sum phases. Updates and events are offered per client. Observed stamps, RPCs and echoes span all clients. Timing, CPU, packet, byte and rate columns are medians of phase measurements. Percentiles are per phase, with no pooling of samples across phases.",
        "- World and flush timers can overlap. Server counters cover the measurement window. Callbacks may complete during the subsequent drain.",
        "- Windows kernel and user CPU time uses 100% per logical processor. Coarse accounting ticks can distort short bursts. QueryProcessCycleTime and QueryThreadCycleTime provide supplementary million cycles per second (Mcycles/s), which vary with CPU frequency.",
        "- Outbound server traffic combines primary payloads after packet handlers and secondary UDP sends to clients. It excludes IP/UDP headers, internal forwarding and client uplink. One kB is 1,000 bytes. Loopback results depend on local scheduling and competing activity.",
        "", "## Raw captures", "",
    ]
    if config.get("DisableFrequencyLimit", False):
        lines.insert(2, "**Diagnostic run.** The plugin property frequency limiter was disabled for this capture.\n")
    for folder in folders:
        files = ["server"] + [f"client{i}" for i in range(1, CLIENTS + 1)]
        if (folder / "activity.csv").is_file():
            files.append("activity")
        lines.append(f"- {folder.name} · " + " · ".join(f"[{name}]({folder.name}/{name}.csv)" for name in files))
    return "\n".join(lines) + "\n"


def main(root):
    cfg = json.loads((root / "system.json").read_text(encoding="utf-8-sig"))
    modes, pairs, hz, seconds = cfg["Modes"], cfg["Pairs"], cfg["Hz"], cfg["Seconds"]
    require(cfg["Clients"] == CLIENTS and pairs > 0 and seconds > 0 and hz > 0, "Invalid benchmark settings")
    require(modes and len(set(modes)) == len(modes) and set(modes) <= {"Native", "Workers", "WorkersTick"},
            "Invalid benchmark modes")
    loads = [int(value) for value in cfg["Loads"].split(",")] * cfg["Repeats"]
    require(loads and min(loads) >= CLIENTS, "Invalid benchmark phases")
    runs, folders = [], []
    for pair in range(1, pairs + 1):
        for mode in modes if pair % 2 else reversed(modes):
            folder = root / f"{mode}-{pair}"
            folders.append(folder)
            runs.extend(read_run(folder, pair, mode, loads, hz, seconds))

    # Publish only after all expected processes, phases and counts have passed validation.
    summary = list(summarize(runs))
    write_csv(root / "runs.csv", runs)
    write_csv(root / "summary.csv", summary)
    (root / "report.md").write_text(report(cfg, summary, folders), encoding="utf-8")
    print(f"Verified {len(folders)} runs, {len(runs)} phases. Wrote {root / 'report.md'}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("benchmark", type=Path, help="Saved/Benchmarks/<timestamp> directory")
    try:
        main(parser.parse_args().benchmark)
    except (OSError, ValueError, KeyError, TypeError, csv.Error) as exc:
        parser.error(str(exc))
