# BlackBoxRS

![Python 3.10+](https://img.shields.io/badge/python-3.10%2B-blue)
![ROS 2 Humble (verified)](https://img.shields.io/badge/ROS%202-Humble%20(verified)-brightgreen)
![License MIT](https://img.shields.io/badge/license-MIT-green)

A lightweight daemon watches a ROS 2 robot's graph and host; when a failure fires, it builds a bundle you can read: timeline, raw evidence, a likely-cause narrative and, when one can be derived, a preflight rule or bounded runtime telemetry contract so the same failure blocks or guards the next launch.

**Turns a robot failure into a full incident report with one command: an incident recorder for ROS 2 that packages a reproducible evidence bundle.**

Validated on a real GO2 recording, about 94k messages over 330 s, replayed offline: zero anomalies raised on the clean recording, and an injected `/utlidar/robot_pose` dropout reported at the configured 3.0 s dead-topic timeout.

## What it does

- Captures ROS 2 topic and host telemetry (Python default backend, plus an opt-in bounded C++ capture plane `blackbox_capture_cpp` with MCAP fidelity gates) and runs seven anomaly detectors with hysteresis and latched frequency detection.
- Builds tamper-evident incident bundles (`manifest.json` integrity verification via `incident verify` and deterministic `incident replay`) in which every claim in `report.md` links to the evidence file behind it.
- Fingerprints failures, ranks likely causes with graph-churn damping, and attaches a confidence score.
- Derives preflight rules and experience-derived runtime telemetry contracts from verified bundles (`prevention adopt`, `adopt-telemetry-health`, `guard`).

## Bounded Runtime Telemetry Guard Scope

In a bounded local ROS 2 evaluation, BlackBoxRS derived a telemetry-health contract from genuine GO2 bag evidence and prevented selected semantic arrival-liveness failures while admitting selected nearby healthy conditions. The hardened guard rejected topic remapping, mismatched declared context labels, trusted-evidence tampering, and unsupported dependent-process escape within its documented Linux process model. It enforces exact topic type and compatible QoS. Thresholds remain session-derived and require multi-session and live-robot validation.

Evidence status: stale. The GO2 bag run was done at commit `ec6a902` and has not been repeated on later source ([details](docs/EXPERIENCE_DERIVED_RUNTIME_CONTRACTS.md#11-results)).

## Results

| Measure | Value |
|---|---|
| Recorded GO2 messages replayed | about 94k |
| Recording length (s) | 330 |
| Anomalies on the clean recording | 0 |
| Injected `/utlidar/robot_pose` dropout, configured dead-topic timeout (s) | 3.0 |
| Native C++ capture plane | Opt-in (`capture.backend: cpp`); GCC/Clang/ASan/UBSan/libFuzzer & MCAP fidelity gated |

## Quick start

```bash
git clone https://github.com/yusufdxb/BlackBoxRS.git
cd BlackBoxRS
./setup.sh
source .venv/bin/activate

robot-blackbox init                    # 1. initialise
robot-blackbox start --foreground &    # 2. run the daemon (-f shows live output)
                                       # 3. ... your robot runs, anomalies fire and get logged ...
robot-blackbox incident build --since 5m                    # 4. build a bundle
BUNDLE=$(ls -d ~/.blackboxrs/incidents/inc_* | tail -1)    # newest bundle
robot-blackbox incident show "$BUNDLE"                      # 5. read the report
robot-blackbox incident verify "$BUNDLE"                    # 6. verify checksums
robot-blackbox prevention adopt --from-incident "$BUNDLE"   # 7. adopt a rule
robot-blackbox preflight               # 8. next launch: the rule fires first
```

Observer mode (capture from a laptop), the opt-in C++ native capture plane, and offline demos are in [docs/DEVELOPMENT.md](docs/DEVELOPMENT.md), [docs/native_capture_architecture.md](docs/native_capture_architecture.md), and [docs/RUNTIME_TELEMETRY_DEMO.md](docs/RUNTIME_TELEMETRY_DEMO.md).

## Architecture

```mermaid
graph TD
    subgraph Daemon["BlackBoxRS daemon"]
        Monitors["ros_monitor + system_monitor + recording (Python / opt-in C++)"]
        EventBus["core.event_bus"]
        Anomaly["anomaly_engine"]
        Writer["logging.RotatingJsonlWriter"]
        Monitors --> EventBus
        EventBus --> Anomaly
        EventBus --> Writer
    end

    Logs["~/.blackboxrs/logs/*.jsonl"]
    Writer --> Logs

    subgraph Build["blackboxrs incident build"]
        Builder["IncidentBuilder over the log slice"]
        Events["events.jsonl"]
        Triggers["triggers"]
        Signatures["signatures"]
        Snapshots["snapshots"]
        Timeline["timeline"]
        Fingerprint["fingerprint"]
        Cause["likely-cause"]
        Report["report.md"]
        Builder --> Events
        Events --> Triggers
        Events --> Signatures
        Events --> Snapshots
        Events --> Timeline
        Events --> Fingerprint
        Events --> Cause
        Events --> Report
    end

    Logs --> Builder

    IncidentDir["~/.blackboxrs/incidents/inc_(id)/"]
    Report --> IncidentDir

    subgraph Preflight["blackboxrs preflight & runtime guard"]
        Rules["Loaded PreventionRules (YAML)"]
        Checks["topic_present / qos_match / telemetry_health"]
        PReport["PreflightReport & Runtime Guard"]
        Rules --> Checks
        Checks --> PReport
    end

    IncidentDir --> Rules
```

The full system design is in [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md).

## Validation

| Component | Evidence | Environment |
|---|---|---|
| Offline bag replay, dead-topic detector | Clean replay; injected dropout found at 3.0 s | Recorded GO2 bag, replayed offline |
| Observer mode & live ROS integration | Dead topic & adversarial guard tests over DDS | Docker ROS 2 Humble CI |
| Native C++ capture plane (opt-in) | GCC/Clang/ASan/UBSan/libFuzzer, MCAP fidelity & storage-fault accounting | Hosted CI & Docker Humble |
| Seven detectors | FPR/TPR per detector | Synthetic event stream |
| Throughput | Event bus, writer, pipeline benchmarks | Workstation and hosted CI |

## Limitations

- Capture is single-host: one daemon or one observer describes one host per bundle.
- Real-robot evidence is offline replay of a recorded GO2 bag and bounded local ROS 2 guard evaluations, not live on-robot actuation closure.
- Detector FPR and TPR are measured on a synthetic stream.
- Likely-cause weights are hand-calibrated; confidence below 0.5 carries a caveat in the report.
- The native C++ capture backend remains opt-in behind [docs/native_capture_promotion_gate.md](docs/native_capture_promotion_gate.md).

## Documentation

- [docs/RESULTS.md](docs/RESULTS.md): the GO2 bag replay with its incident report screenshot, committed example bundles, and problem statement.
- [docs/VALIDATION.md](docs/VALIDATION.md): evidence per component, test and CI details, full limitations.
- [docs/EXPERIENCE_DERIVED_RUNTIME_CONTRACTS.md](docs/EXPERIENCE_DERIVED_RUNTIME_CONTRACTS.md) & [docs/TELEMETRY_RUNTIME_GUARD.md](docs/TELEMETRY_RUNTIME_GUARD.md): runtime telemetry contracts and guard boundaries.
- [docs/native_capture_architecture.md](docs/native_capture_architecture.md) & [docs/native_capture_benchmarks.md](docs/native_capture_benchmarks.md): C++ capture plane architecture and benchmarks.
- [docs/DEVELOPMENT.md](docs/DEVELOPMENT.md), [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md), [docs/QUICKSTART_REMOTE.md](docs/QUICKSTART_REMOTE.md), [docs/BENCHMARKS.md](docs/BENCHMARKS.md), [docs/DETECTOR_CHARACTERISTICS.md](docs/DETECTOR_CHARACTERISTICS.md).

MIT license, see [LICENSE](LICENSE). Maintainer: Yusuf Guenena ([yusufdxb](https://github.com/yusufdxb)).
