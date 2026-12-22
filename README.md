# BlackBoxRS

![Python 3.10+](https://img.shields.io/badge/python-3.10%2B-blue)
![ROS 2 Humble (verified)](https://img.shields.io/badge/ROS%202-Humble%20(verified)-brightgreen)
![License MIT](https://img.shields.io/badge/license-MIT-green)

**A flight recorder for ROS 2 robots. When something fails, one command turns the recorded data into an incident report with a timeline, the raw evidence, a likely cause and, where possible, a check that blocks the same failure at the next launch.**

**Best evidence: a real Unitree GO2 recording, about 94k messages over 330 s, replayed offline.** The clean recording raised no anomaly. When the robot's pose topic was cut out of it artificially, the loss was reported after the configured 3.0 s.

Not shown: capture on a robot during a real failure. The dropout was injected, the recording was replayed on a desktop, and detector error rates come from synthetic data.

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

If no failure was recorded in that time, there is no rule to adopt. To replay your own recording, use `robot-blackbox replay-bag` ([docs/RESULTS.md](docs/RESULTS.md)). Capture from a laptop is described in [docs/QUICKSTART_REMOTE.md](docs/QUICKSTART_REMOTE.md).

## How it works

```mermaid
flowchart TD
    R["Robot topics and host load"] --> D["Daemon: seven anomaly detectors, rotating log"]
    B["Recorded rosbag2"] --> D2["replay-bag: same detectors, offline"]
    D --> I["Incident bundle: timeline, evidence, likely cause, checksums"]
    D2 --> I
    I --> H["You read report.md"]
    I --> P["Adopted rule"]
    P --> F["preflight: blocks a launch that would repeat the failure"]
```

New bundles carry a `manifest.json` with checksums, so later changes are detected. The recorder is written in Python; a C++ capture backend is available but off by default ([status](docs/native_capture_promotion_gate.md)). Full design: [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md).

## Limitations

- Real-robot evidence is offline replay of one GO2 recording. The recording is private; the 20 s example incident is included.
- One daemon describes one host.
- Detector false-alarm and detection rates are measured on synthetic events ([docs/DETECTOR_CHARACTERISTICS.md](docs/DETECTOR_CHARACTERISTICS.md)).
- Likely-cause weights are set by hand. A confidence below 0.5 carries a warning in the report.

## Experimental: stopping a program when its data stops

The runtime guard starts a program only when a topic it depends on is healthy, and stops it when messages stop arriving, come too slowly, or carry timestamps that no longer advance. The limits for one topic were derived from the GO2 recording. In a desktop ROS 2 test with selected cases, the guard admitted 6 of 6 healthy conditions and blocked 7 of 7 faulty ones.

It checks that data arrives, not that it is correct, and it cannot tell which robot the data comes from. The limits come from a single session, and it has never guarded a live robot.

**Evidence status: stale.** The run on the GO2 recording was made at commit `ec6a902`. The code has changed since, and the run has not been repeated. Exact scope: [guard boundary](docs/TELEMETRY_RUNTIME_GUARD.md); results: [report](docs/EXPERIENCE_DERIVED_RUNTIME_CONTRACTS.md#11-results).

## Documentation

- [docs/RESULTS.md](docs/RESULTS.md): the GO2 replay and the example bundles. [docs/VALIDATION.md](docs/VALIDATION.md): evidence, tests and limits per component.
- [docs/DEVELOPMENT.md](docs/DEVELOPMENT.md): setup, commands, roadmap. [docs/BENCHMARKS.md](docs/BENCHMARKS.md): throughput.
- [docs/native_capture_architecture.md](docs/native_capture_architecture.md): the C++ backend. [docs/RUNTIME_TELEMETRY_DEMO.md](docs/RUNTIME_TELEMETRY_DEMO.md): guard demo with ROS 2.

Related: [policy-health-monitor](https://github.com/yusufdxb/policy-health-monitor) watches a learned policy while it runs; BlackBoxRS documents a failure afterwards. The two are not integrated.

MIT license, see [LICENSE](LICENSE). Maintainer: Yusuf Guenena ([yusufdxb](https://github.com/yusufdxb)).
