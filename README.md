# BlackBoxRS

![Python 3.10+](https://img.shields.io/badge/python-3.10%2B-blue)
![ROS 2 Humble (verified)](https://img.shields.io/badge/ROS%202-Humble%20(verified)-brightgreen)
![License MIT](https://img.shields.io/badge/license-MIT-green)

An incident recorder for ROS 2 robots. A lightweight daemon watches the ROS 2 graph and host; when a failure fires, one command builds a bundle you can read: timeline, raw evidence, a likely-cause narrative and, when one can be derived, a preflight rule you can adopt so the same failure blocks the next launch.

## Headline result

**Turns a robot failure into a full incident report with one command: an incident recorder for ROS 2 that packages a reproducible evidence bundle.**

Validated on a real GO2 recording, about 94k messages over 330 s, replayed offline: zero anomalies raised on the clean recording, and an injected /utlidar/robot_pose dropout reported at the configured 3.0 s dead-topic timeout.

## What it does

- Captures ROS 2 topic and host telemetry and runs seven anomaly detectors, with hysteresis against single noisy samples.
- Builds an incident bundle in which every claim in `report.md` links to the evidence file behind it.
- Fingerprints failures, ranks likely causes and attaches a confidence score.
- Turns an incident into a preflight rule that blocks the next launch when the precursor reappears.
- Runs onboard or as an observer from a laptop over DDS, and replays recorded bags offline.

## Results

| Measure | Value |
|---|---|
| Recorded GO2 messages replayed | about 94k |
| Recording length (s) | 330 |
| Anomalies on the clean recording | 0 |
| Injected `/utlidar/robot_pose` dropout, configured dead-topic timeout (s) | 3.0 |
| Tests passing in CI | 547 (2 gated skips) |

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
robot-blackbox prevention adopt --from-incident "$BUNDLE"   # 6. adopt a rule
robot-blackbox preflight               # 7. next launch: the rule fires first
```

Observer mode (capture from a laptop) and the offline replay command are in [docs/DEVELOPMENT.md](docs/DEVELOPMENT.md) and [docs/RESULTS.md](docs/RESULTS.md).

## Architecture

```mermaid
graph TD
    subgraph Daemon["BlackBoxRS daemon"]
        Monitors["ros_monitor + system_monitor + recording"]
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

    subgraph Preflight["blackboxrs preflight"]
        Rules["Loaded PreventionRules (YAML)"]
        Checks["topic_present / qos_match / node_*"]
        PReport["PreflightReport: pass / warn / block"]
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
| Observer mode | Dead topic fires over DDS within 8 s deadline | Docker ROS 2 Humble CI |
| Seven detectors | FPR/TPR per detector | Synthetic event stream |
| Throughput | Event bus, writer, pipeline benchmarks | Workstation and hosted CI |
| Test suite | 547 pass, 2 gated skips | CI, Python 3.10 to 3.12 |

## Limitations

- Capture is single-host: one daemon or one observer describes one host per bundle.
- Real-robot evidence is offline replay of a recorded GO2 bag, run off to the side of the robot's stack rather than inside its control loop.
- Detector FPR and TPR are measured on a synthetic stream.
- Likely-cause weights are hand-calibrated; confidence below 0.5 carries a caveat in the report.

## Documentation

- [docs/RESULTS.md](docs/RESULTS.md): the GO2 bag replay with its incident report screenshot, the committed example bundles and the problem statement.
- [docs/VALIDATION.md](docs/VALIDATION.md): evidence per component, test and CI details, full limitations.
- [docs/DEVELOPMENT.md](docs/DEVELOPMENT.md): run modes, features, observer quick start, the loop, roadmap.
- [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md): system design.
- [docs/QUICKSTART_REMOTE.md](docs/QUICKSTART_REMOTE.md): remote observer walkthrough.
- [docs/BENCHMARKS.md](docs/BENCHMARKS.md): throughput benchmarks.
- [docs/DETECTOR_CHARACTERISTICS.md](docs/DETECTOR_CHARACTERISTICS.md): per-detector FPR and TPR.
- [docs/design/orphan_detector_producers.md](docs/design/orphan_detector_producers.md): design note.

MIT license, see [LICENSE](LICENSE). Maintainer: Yusuf Guenena ([yusufdxb](https://github.com/yusufdxb)).
