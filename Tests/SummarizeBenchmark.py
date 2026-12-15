"""Validate and summarize one complete Tests/Benchmark.ps1 output directory."""

import argparse
import csv
import json
import math
import re
from pathlib import Path
from statistics import mean, median


CLIENT_LATENCY = "property_p50_ms property_p95_ms rpc_p50_ms rpc_p95_ms".split()
FRAME_TIMING = ["elapsed_s", "frames", "fps"]
SERVER = ("echo_p50_ms echo_p95_ms elapsed_s frames fps world_mean_ms world_p95_ms "
          "flush_mean_ms flush_p95_ms process_cpu_pct game_thread_cpu_pct "
          "primary_bytes primary_packets secondary_bytes secondary_packets "
          "process_mcycles_s game_thread_mcycles_s").split()
NATIVE = ["native_passes", "native_hz"]
COUNTS = "updates events stamp_offered observed rpcs echoes".split()
MEASURES = CLIENT_LATENCY + SERVER + ["bytes", "packets", "kB_s", "packets_s", "process_mcycles_frame"]


def require(condition, message):
    if not condition:
        raise ValueError(message)


def read_peer(path, phases, server=False, require_native=False, require_client_fps=False):
    fields = ["echoes"] + SERVER if server else ["observed", "rpcs"] + CLIENT_LATENCY
    with path.open(encoding="utf-8-sig", newline="") as source:
        reader = csv.DictReader(source, strict=True)
        header = reader.fieldnames or []
        if server and (require_native or any(key in header for key in NATIVE)):
            fields += NATIVE
        if not server and (require_client_fps or any(key in header for key in FRAME_TIMING)):
            fields += FRAME_TIMING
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
                number = float if name.endswith(("_ms", "_pct", "_s")) or name in ("fps", "native_hz") else int
                value = number(raw[name])
            except ValueError as error:
                raise ValueError(f"{where} invalid {name}={raw[name]}") from error
            require(math.isfinite(value) and value >= 0, f"{where} invalid {name}={value}")
            row[name] = value
        for name in ("echo",) if server else ("rpc", "property"):
            require(row[name + "_p50_ms"] <= row[name + "_p95_ms"], f"{where} inverted {name} percentiles")
        if "fps" in row:
            require(all(row[key] > 0 for key in FRAME_TIMING), f"{where} missing frame measurements")
            require(abs(row["fps"] - row["frames"] / row["elapsed_s"]) <= 0.001,
                    f"{where} fps disagrees with frame count and elapsed time")
        if server:
            for key in ("primary_bytes", "primary_packets", "process_mcycles_s", "game_thread_mcycles_s"):
                require(row[key] > 0, f"{where} missing {key}")
            for key in ("secondary_bytes", "secondary_packets"):
                require((row[key] > 0) == (expected["mode"] != "Native"), f"{where} unexpected {key}={row[key]}")
        else:
            require(row["rpcs"] == expected["events"], f"{where} incorrect RPC count")
            require(0 < row["observed"] <= expected["updates"], f"{where} invalid stamp count")
        result.append(row)
    return result


def check_native(row, mode, seconds, where):
    passes, rate, elapsed = row["native_passes"], row["native_hz"], row["elapsed_s"]
    # The CSV rounds rates and elapsed time independently.
    require(abs(rate - passes / elapsed) <= 0.001,
            f"{where} native_hz={rate} disagrees with {passes} native passes in {elapsed}s")
    if mode == "Native":
        require(passes == row["frames"] and abs(rate - row["fps"]) <= 0.001,
                f"{where} native_hz={rate} inconsistent with {row['fps']} achieved FPS")
    else:
        # A single pass at a measurement boundary is material in short windows.
        tolerance = max(0.2, 1 / seconds)
        require(1 - tolerance <= rate <= 1 + tolerance,
                f"{where} native_hz={rate} outside {1 - tolerance:g} to {1 + tolerance:g} Hz")


def check_uncapped(folder, mode, clients):
    for index in range(clients + 1):
        path = folder / (f"client{index}.log" if index else "server.log")
        with path.open(encoding="utf-8-sig", errors="replace") as source:
            line = next((line for line in source if "RMT_BENCH_CONFIG " in line), "")
        settings = dict(re.findall(r"(\w+)=(\S+)", line))
        expected = dict(mode=mode, uncapped="1", maxfps="0.0", effective="0.0")
        if not index:
            expected["netrate"] = "0"
        require(expected.items() <= settings.items(), f"{path} missing uncapped runtime settings")


def read_run(folder, pair, mode, loads, hz, seconds, client_count, require_native=False, require_client_fps=False):
    require(not (folder / "fail.flag").exists(), f"{folder} contains fail.flag")
    require((folder / "pass.flag").is_file(), f"{folder} missing pass.flag")
    names = [f"client{i}.csv" for i in range(1, client_count + 1)]
    expected = set(names)
    found = {p.name for p in folder.iterdir() if p.is_file() and p.stem.lower().startswith("client")
             and p.suffix.lower() == ".csv"}
    require(found == expected, f"{folder} expected {client_count} client CSVs, "
            f"missing {sorted(expected - found)}, extra {sorted(found - expected)}")
    steps = hz * seconds
    phases = [dict(mode=mode, phase=i, actors=n, hz=hz, updates=steps * n, events=steps * ((n + 19) // 20))
              for i, n in enumerate(loads, 1)]
    server = read_peer(folder / "server.csv", phases, server=True, require_native=require_native)
    clients = [read_peer(folder / name, phases, require_client_fps=require_client_fps) for name in names]
    for phase, sender, peers in zip(phases, server, zip(*clients)):
        if "native_hz" in sender:
            check_native(sender, mode, seconds, f"{folder} phase {phase['phase']}")
        expected_echoes = client_count * phase["events"]
        require(sender["echoes"] == expected_echoes, f"{folder} phase {phase['phase']} expected "
                f"{expected_echoes} echoes from {client_count} clients, found {sender['echoes']}")
        offered = phase["updates"] * client_count
        observed = sum(peer["observed"] for peer in peers)
        total = sender["primary_bytes"] + sender["secondary_bytes"]
        packets = sender["primary_packets"] + sender["secondary_packets"]
        elapsed = sender["elapsed_s"]
        rates = [peer["fps"] for peer in peers if "fps" in peer]
        if rates:
            for name, peer in zip(names, peers):
                require(peer.get("elapsed_s") == elapsed,
                        f"{folder / name} phase {phase['phase']} missing or mismatched server timing window")
        yield dict(pair=pair, phase=phase["phase"], mode=mode, actors=phase["actors"], hz=hz,
                   samples=1, updates=phase["updates"], events=phase["events"],
                   stamp_offered=offered, observed=observed, stamp_pct=100 * observed / offered,
                   rpcs=sum(peer["rpcs"] for peer in peers), echoes=sender["echoes"],
                   **{key: median(peer[key] for peer in peers) for key in CLIENT_LATENCY},
                   **{key: sender[key] for key in SERVER},
                   bytes=total, packets=packets, kB_s=total / (1000 * elapsed), packets_s=packets / elapsed,
                   process_mcycles_frame=sender["process_mcycles_s"] * elapsed / sender["frames"],
                   clients=client_count, native_passes=sender.get("native_passes"), native_hz=sender.get("native_hz"),
                   client_frames=sum(peer["frames"] for peer in peers) if rates else None,
                   client_fps_mean=mean(rates) if rates else None, client_fps_min=min(rates) if rates else None)


def summarize(runs):
    groups = {}
    timing_formats = set()
    for row in runs:
        groups.setdefault((row["mode"], row["actors"], row["hz"], row["clients"]), []).append(row)
        timing_formats.add(row["client_frames"] is not None)
    require(len(timing_formats) <= 1, "Missing client frame measurements in some runs")
    for (mode, actors, hz, clients), rows in groups.items():
        row = dict(mode=mode, actors=actors, hz=hz, samples=len(rows))
        row.update({key: sum(item[key] for item in rows) for key in COUNTS})
        row["stamp_pct"] = 100 * row["observed"] / row["stamp_offered"]
        row.update({key: median(item[key] for item in rows) for key in MEASURES})
        row["clients"] = clients
        measured = [item for item in rows if item["native_hz"] is not None]
        require(not measured or len(measured) == len(rows), f"{mode} {actors} actors missing native rates in some runs")
        row["native_passes"] = sum(item["native_passes"] for item in measured) if measured else None
        row["native_hz"] = median(item["native_hz"] for item in measured) if measured else None
        # Each phase in a group has the same client count, so every client window has equal weight.
        for key, aggregate in (("client_frames", sum), ("client_fps_mean", mean), ("client_fps_min", min)):
            row[key] = aggregate(item[key] for item in rows) if rows[0][key] is not None else None
        yield row


def write_csv(path, rows):
    with path.open("w", encoding="utf-8", newline="") as output:
        writer = csv.DictWriter(output, fieldnames=list(rows[0]))
        writer.writeheader()
        for row in rows:
            writer.writerow({k: round(v, 6) if isinstance(v, float) else v for k, v in row.items()})


def attach_drain_counts(folder, phases):
    path = folder / "server.log"
    if not path.is_file():
        return False
    samples = re.findall(r"RMT_BENCH_DRAIN phase=(\d+) timed_echoes=(\d+) expected=(\d+) drain_ms=(\S+)",
                         path.read_text(encoding="utf-8-sig", errors="replace"))
    if not samples:
        return False  # Earlier captures predate drain instrumentation.
    require(len(samples) == len(phases), f"{path} incomplete drain measurements")
    for row, (phase, timed, expected, ms) in zip(phases, samples):
        require(int(phase) == row["phase"] and int(timed) <= int(expected) == row["echoes"]
                and math.isfinite(float(ms)) and float(ms) >= 0, f"{path} invalid drain measurements")
        row.update(timed_echoes=int(timed), drain_ms=float(ms))
    return True


def worker_diagnostics(folders, loads, config):
    cycles, packets = [], []
    for folder in folders:
        mode, pair = folder.name.rsplit("-", 1)
        path = folder / "server.log"
        if mode == "Native" or not path.is_file():
            continue
        log = path.read_text(encoding="utf-8-sig", errors="replace")
        samples = re.findall(r"RMT_BENCH_MCYCLES_S main=([\d.]+) properties=([\d.]+) "
                             r"rpc=([\d.]+) variables_profile=([\d.]+)", log)
        if samples:
            require(len(samples) == len(loads), f"{path} incomplete per-worker CPU measurements")
            for i, (actors, sample) in enumerate(zip(loads, samples), 1):
                main, properties, rpc, other = map(float, sample)
                cycles.append(dict(mode=mode, pair=pair, phase=i, actors=actors,
                                   main_mcycles_s=main, properties_mcycles_s=properties,
                                   rpc_mcycles_s=rpc, variables_profile_mcycles_s=other))
        totals = re.findall(r"RMT_PACKET_COMPRESSION packets=(\d+) compressed=(\d+) "
                            r"before=(\d+) after=(\d+)", log)
        if totals:
            require(len(totals) == 1, f"{path} multiple packet totals")
            count, compressed, before, after = map(int, totals[0])
            require(0 < after <= before and compressed <= count and
                    before - after >= 16 * compressed and
                    (compressed > 0 or before == after), f"{path} invalid compression totals")
            require(not config.get("DisableCompression") or not compressed,
                    f"{path} compression was active during the uncompressed run")
            packets.append(dict(mode=mode, pair=pair, packets=count, compressed=compressed,
                                before_bytes=before, after_bytes=after, saved_pct=100 * (before-after)/before))
    return cycles, packets


def report(config, rows, folders):
    clients = config["Clients"]
    deliveries = sum(row["rpcs"] for row in rows)
    caps = ("Server and client game frame rates were uncapped. Runtime logs confirmed zero effective frame limits."
            if config.get("Uncapped") else "Server and client frame caps were 30 and 60 FPS.")
    lines = [
        "# Unreal Engine 5.8 replication benchmark", "",
        f"One headless dedicated server and {clients} clients shared a Windows host over loopback. "
        f"Each phase targeted a two-second warmup followed by {config['Seconds']} seconds at "
        f"{config['Hz']} updates/s per active actor. {caps}", "",
        f"Verified all {len(folders)} scheduled runs. Across the measured phases, all {clients} clients "
        f"received every expected reliable multicast, totaling {deliveries:,} deliveries and {deliveries:,} server echoes.", "",
        "[System and settings](system.json) · [Individual phases](runs.csv) · [Grouped metrics](summary.csv)", "",
        "## Delivery and callback latency", "",
        "| Mode | Actors | Phases | Stamps observed | Stamp p50 / p95 ms | RPC p50 / p95 ms | Echo p95 ms |",
        "|---|---:|---:|---:|---:|---:|---:|",
    ]
    for row in rows:
        lines.append(("| {mode} | {actors} | {samples} | {stamp_pct:.2f}% | {property_p50_ms:.2f} / "
                      "{property_p95_ms:.2f} | {rpc_p50_ms:.2f} / {rpc_p95_ms:.2f} | {echo_p95_ms:.2f} |").format(**row))
    if rows[0]["client_fps_mean"] is not None:
        lines += ["", "## Game frame rates", "",
                  "| Mode | Actors | Server FPS | Mean client FPS | Slowest client FPS | Client frames |",
                  "|---|---:|---:|---:|---:|---:|"]
        for row in rows:
            lines.append(("| {mode} | {actors} | {fps:.2f} | {client_fps_mean:.2f} | "
                          "{client_fps_min:.2f} | {client_frames:,} |").format(**row))
        lines += ["", "Each client counted world tick completions inside the server's exact timed window "
                  "using the shared Windows performance counter. The mean and minimum use all individual "
                  "client windows across phases at each load. Client frames are summed. Server FPS is the "
                  "median across phases. The tests ran with `-nullrhi`, so FPS counts game ticks with rendering disabled."]
    lines += ["", "## Server timing and traffic", "",
              "| Mode | Actors | FPS | Native Hz | World mean / p95 ms | Flush mean / p95 ms | CPU % | Game thread % | Process / game thread Mcycles/s | Process Mcycles/frame | kB/s | Packets/s |",
              "|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|"]
    for row in rows:
        rate = f"{row['native_hz']:.3f}" if row["native_hz"] is not None else "—"
        lines.append(("| {mode} | {actors} | {fps:.2f} | {rate} | {world_mean_ms:.3f} / {world_p95_ms:.3f} | "
                      "{flush_mean_ms:.3f} / {flush_p95_ms:.3f} | {process_cpu_pct:.2f} | "
                      "{game_thread_cpu_pct:.2f} | {process_mcycles_s:.2f} / {game_thread_mcycles_s:.2f} | "
                      "{process_mcycles_frame:.3f} | {kB_s:.2f} | {packets_s:.2f} |").format(rate=rate, **row))
    lines += [
        "", "## Method and limits", "",
        "- Native uses Unreal's IP driver. Workers and WorkersTick use eight replication workers with pending tick intervals of 0.1 s and 0 s respectively. Each mode starts fresh processes. Even pairs reverse the order.",
        "- Native Hz measures Unreal's server actor replication passes per second. Where recorded, the audit expects one pass per frame in Native and one per second in worker modes. A dash marks older captures without these counters.",
        "- Each step updates four fields on every active actor and emits one reliable multicast per group of up to 20 active actors. Stamps observed counts unique property callbacks across all clients divided by offered updates across all clients. Intermediate states can coalesce.",
        f"- Latency runs from the server's step timestamp to the game-thread callback or returning echo. It includes scheduling and processing. Only observed stamps contribute. Client p50 and p95 values are medians of the {clients} client percentiles. Echo percentiles cover all responses on the server.",
        "- Summary counts sum phases. Updates and events are offered per client. Observed stamps, RPCs and echoes span all clients. Server timing, CPU, packet, byte and rate columns are medians of phase measurements. Percentiles are per phase, with no pooling of samples across phases.",
        "- The server emits at most one update step per frame. Slow frames can extend a phase. Rates use the actual elapsed time in runs.csv. World and flush timers can overlap. Callbacks may complete during the subsequent drain.",
        "- Windows kernel and user CPU time uses 100% per logical processor. Coarse accounting ticks can distort short bursts. QueryProcessCycleTime and QueryThreadCycleTime provide supplementary million cycles per second (Mcycles/s), which vary with CPU frequency.",
        "- Process Mcycles/frame divides server process cycles by completed server ticks. With no cap, compare this alongside cycles per second because faster runs may execute many more ticks in the same interval.",
        "- Outbound server traffic combines primary payloads after packet handlers and secondary UDP sends to clients. It excludes IP/UDP headers, internal forwarding and client uplink. One kB is 1,000 bytes. Loopback results depend on local scheduling and competing activity.",
        "", "## Raw captures", "",
    ]
    extra = sorted({row["actors"] for row in rows if row["actors"] < clients})
    if extra:
        counts = ", ".join(f"{n} active + {clients - n} idle" for n in extra)
        lines.insert(2, f"Each client used one owned actor for reliable echoes. Smaller loads had {counts} "
                     "actors in each mode. Idle actors stayed awake at 1 Hz with unchanged properties. "
                     "The tables count active actors only.\n")
    if config.get("DisableFrequencyLimit", False):
        lines.insert(2, "**Diagnostic run.** The plugin property frequency limiter was disabled for this capture.\n")
    if config.get("DisableCompression", False):
        lines.insert(2, "**Diagnostic run.** Packet compression was disabled for this capture.\n")
    for folder in folders:
        files = ["server"] + [f"client{i}" for i in range(1, clients + 1)]
        if (folder / "activity.csv").is_file():
            files.append("activity")
        lines.append(f"- {folder.name} · " + " · ".join(f"[{name}]({folder.name}/{name}.csv)" for name in files))
    return "\n".join(lines) + "\n"


def main(root):
    cfg = json.loads((root / "system.json").read_text(encoding="utf-8-sig"))
    modes, pairs, hz, seconds = cfg["Modes"], cfg["Pairs"], cfg["Hz"], cfg["Seconds"]
    clients = cfg["Clients"]
    require(isinstance(clients, int) and 2 <= clients <= 60, "Clients must be an integer from 2 to 60")
    require(pairs > 0 and seconds > 0 and hz > 0, "Invalid benchmark settings")
    require(modes and len(set(modes)) == len(modes) and set(modes) <= {"Native", "Workers", "WorkersTick"},
            "Invalid benchmark modes")
    loads = [int(value) for value in cfg["Loads"].split(",")] * cfg["Repeats"]
    require(loads and 1 <= min(loads) and max(loads) <= 4095, "Use 1 to 4095 active actors per phase")
    runs, folders, drain_formats = [], [], set()
    for pair in range(1, pairs + 1):
        for mode in modes if pair % 2 else reversed(modes):
            folder = root / f"{mode}-{pair}"
            folders.append(folder)
            runs.extend(read_run(folder, pair, mode, loads, hz, seconds, clients,
                                 require_native=cfg.get("WorkerNativeHz") == 1,
                                 require_client_fps=cfg.get("ClientFPS") or cfg.get("Uncapped")))
            if cfg.get("Uncapped"):
                check_uncapped(folder, mode, clients)
            drain_formats.add(attach_drain_counts(folder, runs[-len(loads):]))

    # Publish only after all expected processes, phases and counts have passed validation.
    require(len(drain_formats) == 1, "Missing drain measurements in some runs")
    summary = list(summarize(runs))
    cycles, packets = worker_diagnostics(folders, loads, cfg)
    details = report(cfg, summary, folders)
    if True in drain_formats:
        details += ("\nIn runs.csv, timed_echoes counts replies received inside the measurement window. "
                    "drain_ms measures the additional wait for all replies and client completion reports. "
                    "Server CPU and traffic rates exclude this final wait.\n")
    if cycles:
        write_csv(root / "worker-cycles.csv", cycles)
        details += ("\n[Worker CPU by phase](worker-cycles.csv) covers the send worker, four property workers "
                    "combined, the RPC worker, and the variable and profiling workers. The router, game thread "
                    "and other engine work contribute to process CPU separately.\n")
    if packets:
        write_csv(root / "compression.csv", packets)
        details += ("\n[Packet compression](compression.csv) counts live full-packet payloads across the whole "
                    "run, including setup and warmup. It excludes packet headers and divided packets. "
                    "Use the timed outbound kB/s column for the comparison with native.\n")
    write_csv(root / "runs.csv", runs)
    write_csv(root / "summary.csv", summary)
    (root / "report.md").write_text(details, encoding="utf-8")
    print(f"Verified {len(folders)} runs, {len(runs)} phases. Wrote {root / 'report.md'}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("benchmark", type=Path, help="Saved/Benchmarks/<timestamp> directory")
    try:
        main(parser.parse_args().benchmark)
    except (OSError, ValueError, KeyError, TypeError, csv.Error) as exc:
        parser.error(str(exc))
