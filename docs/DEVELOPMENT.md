# Development

How BlackBoxRS works, how to run it in each mode, and where it is going. System design is in [ARCHITECTURE.md](ARCHITECTURE.md).

## Overview

Incident intelligence for ROS 2 robots, validated by offline replay of a recorded GO2 bag.

When a ROS 2 robot misbehaves in the field, the answer to "what just happened?" is usually an afternoon of SSH, `journalctl`, and manual log digging. BlackBoxRS turns that afternoon into a paragraph.

It runs a lightweight daemon that watches the ROS 2 graph, host, and (optionally) an off-board observer. When a failure fires, one command builds a reproducible **incident bundle**: a timeline, the raw evidence, config and version signatures, a likely-cause narrative grounded in that evidence, and a preflight rule you can adopt so the same failure blocks the next launch instead of recurring on a different robot two weeks later.

The bundle is the artifact. Everything else is plumbing.

## Where it runs

BlackBoxRS does not need to live on the robot.

| Mode | Where it runs | When to use |
|---|---|---|
| **Onboard** (default) | Same host as the ROS 2 graph (Jetson, NUC, on-robot workstation). | You have shell access and want host metrics (CPU, memory, per-process CPU/RSS) in the bundle. |
| **Observer** | Any workstation that can `ros2 topic list` against the robot over DDS. No SSH, no per-robot install. | You're debugging from a laptop, the robot's compute is locked down, or a whole team needs to capture bundles without each person installing a daemon on the robot. |

Observer mode is one config flag:

```yaml
# ~/.blackboxrs/config.yaml
runtime:
  role: observer
  observed_host: go2-edu-01     # free-form label, ends up in every bundle
```

The DDS-bound detectors keep working because they watch the robot's published graph. Host thresholds (CPU, memory) would describe the observer laptop rather than the robot, so the system-monitor pipeline that feeds them auto-disables, and `process_signals` disables with it. Every bundle records both `observer_host` and `observed_host`, so the report names the two sides instead of quietly conflating them.

All seven detectors ship live: `threshold`, `frequency`, `dead_topic`, `qos_mismatch`, `tf_topology`, `clock_skew`, and `process_signals`. See [QUICKSTART_REMOTE.md](QUICKSTART_REMOTE.md) for the five-minute walkthrough from `pip install` to a first remote-captured bundle.

## The loop

```mermaid
graph LR
    O[observe] --> E[explain]
    E --> R[replay]
    R --> P[prevent]

    O --> Od["daemon captures events,<br/>anomalies, host telemetry"]
    E --> Ed["incident builder produces a<br/>bundle: timeline + fingerprint"]
    R --> Rd["bundle is portable;<br/>another engineer<br/>re-renders the report"]
    P --> Pd["preflight rule blocks the<br/>next launch when the<br/>precursor reappears"]
```

`observe` was the v0.3 wedge. `explain -> replay -> prevent` is what turns a recorder into a tool.

## Features

- **Capture.** ROS 2 topic introspection and host telemetry feed seven anomaly detectors (`threshold`, `frequency`, `dead_topic`, `qos_mismatch`, `tf_topology`, `clock_skew`, `process_signals`), all with hysteresis (`min_consecutive_samples`, default 2) so a single noisy sample can't trip a false alarm. JSONL logging with size and age rotation; optional anomaly-triggered `rosbag2` recording. Measured FPR/TPR per detector is published in [DETECTOR_CHARACTERISTICS.md](DETECTOR_CHARACTERISTICS.md).
- **Incident bundles.** `IncidentBuilder` slices the JSONL log into a typed bundle: events, triggers, signatures, timeline, fingerprint, report.
- **Grounded reports.** Every claim in `report.md` resolves to a file in the bundle (`events.jsonl#Ln`, `triggers.json#<id>`). No orphan assertions.
- **Deterministic signatures.** sha256 over ROS distro, RMW, an env subset, attached files, and OS / Python / driver state. Same inputs, same hash.
- **Failure fingerprinting (v1).** A stable id from detector classes, subsystems, signature fields, and topic-set topology. Seed two bundles identically and they collide; perturb any input and the id moves.
- **Likely-cause ranking.** Detector-class weight plus a severity bonus. Confidence below 0.5 carries an explicit caveat; at or above 0.7 the cause is promoted to the summary. Weights are hand-calibrated (`blackboxrs/incident/cause.py:76-84`).
- **Prevention.** `PreventionRule` + `PreflightCheck` YAML I/O and a `PreflightRunner` with 0/1/2 exit codes (pass / block / warn). All seven check kinds are real: `topic_present`, `qos_match`, `node_running` are live rclpy graph queries; `env_var`, `param_value`, `resource_threshold`, `custom_python` run against `os.environ`, the ROS 2 parameter API, `psutil`, and a user-supplied import path. Unknown kinds raise at load time, never silently skip.
- **Observer mode, end to end.** See [VALIDATION.md](VALIDATION.md#tests-and-ci).
- **Offline bag replay.** `robot-blackbox replay-bag` replays a recorded `.mcap` or `.db3` through the real detectors, entirely offline, with a virtual clock pinned to bag time. It reads `.db3` split files (the chunks `ros2 bag record` produces on a long recording) by merging every file `metadata.yaml` lists, not just the first one, a bug that had been silently dropping ~9% of messages.
- **CLI.** `robot-blackbox incident build / show / list / attach`, `preflight`, `prevention adopt --from-incident / list`, `replay-bag`.

## Quick start: observer mode (from a laptop)

The README quick start runs the daemon on the robot. To capture incidents from a workstation that already sees the robot's topics over DDS:

```bash
# Robot on the same DDS domain (ROS_DOMAIN_ID and RMW_IMPLEMENTATION match).
ros2 topic list                        # must return the robot's topics

robot-blackbox init
cat > ~/.blackboxrs/config.yaml <<'YAML'
runtime:
  role: observer
  observed_host: go2-edu-01
YAML

robot-blackbox start --foreground &
# ... drive the robot, watch a failure ...
robot-blackbox incident build --since 5m
robot-blackbox incident show "$(ls -d ~/.blackboxrs/incidents/inc_* | tail -1)"
```

The bundle's `report.md` names both sides:

```
- **Observer**: `my-laptop`
- **Observed**: `go2-edu-01`
```

Host-bound collectors skip themselves automatically, because per-process CPU/RSS and host thresholds would describe the observer laptop rather than the robot. See [QUICKSTART_REMOTE.md](QUICKSTART_REMOTE.md) for DDS setup, troubleshooting, and what each detector measures in observer mode.

## Roadmap

- **Live onboard capture.** Build an incident bundle on the robot during a field failure, extending the recorded-bag evidence in [RESULTS.md](RESULTS.md).
- **Cross-incident clustering.** `cluster_id` is reserved on `FailureFingerprint`; targeted for v0.5.
- **`incident pack` / `unpack`** for portable tarballs.

## Architecture diagram

The component diagram, also in the README. The full system design is in [ARCHITECTURE.md](ARCHITECTURE.md).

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

## Try it in a minute

No robot and no ROS 2 needed, only Python 3.10 or newer.

```bash
git clone https://github.com/yusufdxb/BlackBoxRS.git
cd BlackBoxRS
python3 -m venv .venv && .venv/bin/pip install -q -e .

# 1. Read the incident report built from the GO2 recording with the injected dropout
.venv/bin/robot-blackbox incident show examples/incidents/inc_real_hw_bag_pose_dropout

# 2. Go from a recorded failure to a blocked launch
.venv/bin/python examples/demo_replay_prevention_loop.py
```

The report names the lost topic and links each claim to a line of evidence:

```text
Topic /utlidar/robot_pose stopped emitting messages.
- message: Topic /utlidar/robot_pose has been silent for 3.0s (timeout 3.0s)
- source: events.jsonl#L2231
```

The second command replays a small generated recording, adopts the check derived from it, and tests that check on two launches (shortened):

```text
[3/5] Proving the matching bad launch condition is blocked
[  BLOCK] topic_present      /die has 0 publisher(s); expected >= 1.
[4/5] Proving a nearby valid launch condition passes
[   PASS] topic_present      /die has 1 publisher(s) (>= 1).
```

The ROS graph is simulated in this demo. The bundled example incidents predate checksums, so they can be read but not adopted as rules; the demo builds a fresh one.

## Use it on a robot

`./setup.sh` installs into `.venv` and creates `~/.blackboxrs`. With ROS 2 Humble sourced:

```bash
source .venv/bin/activate
robot-blackbox init
robot-blackbox start --foreground      # leave running; use a second terminal for the rest

# after a failure
robot-blackbox incident build --since 5m
BUNDLE=$(ls -d ~/.blackboxrs/incidents/inc_* | tail -1)
robot-blackbox incident show "$BUNDLE"
robot-blackbox incident verify "$BUNDLE"
robot-blackbox prevention adopt --from-incident "$BUNDLE"
robot-blackbox preflight               # before the next launch
```

If no failure was recorded in that time, there is no rule to adopt. To replay your own recording, use `robot-blackbox replay-bag` ([docs/RESULTS.md](RESULTS.md)). Capture from a laptop is described in [docs/QUICKSTART_REMOTE.md](QUICKSTART_REMOTE.md).
