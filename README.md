# BlackBoxRS

A flight recorder for ROS 2 robots. After a failure, one command turns the recorded data into an incident report with a timeline, the raw evidence and a likely cause.

<a href="examples/incidents/inc_real_hw_bag_pose_dropout"><picture><source media="(prefers-color-scheme: dark)" srcset="docs/figures/dropout-dark.svg"><img src="docs/figures/dropout-light.svg" alt="Messages from four robot topics over ten seconds. The robot pose stops at 5 s and is reported at 8 s, the other topics continue."></picture></a>
<sub>Every line is a message from a real Unitree GO2 recording. The robot's pose was cut out at 5 s. <a href="examples/incidents/inc_real_hw_bag_pose_dropout">The incident report</a></sub>

| Replayed GO2 recording | Result |
|---|---|
| As recorded, about 94,000 messages in 330 s | no alarm from the silent-topic detector |
| Pose topic removed | reported after 3.0 s, the limit that was set |

Recorded on the robot, replayed on a desktop, with an injected fault ([scope](docs/RESULTS.md#best-evidence-and-what-it-does-not-show)).

## What I built

- **Seven detectors** for silent topics, falling rates, clock skew, transform errors, mismatched QoS, process failures and host load.
- **Offline replay.** A recorded bag runs through the silent-topic detector on the recording's own clock, without a robot.
- **The incident bundle.** Every claim in the report points to a line of evidence, and checksums reveal later changes.
- **Rules from failures.** A failure becomes a check, and `preflight` blocks a launch that would repeat it.
- **Two recorders.** Python is the default and is what you get here. A C++ recorder with bounded memory that counts the messages it drops is included; it needs a ROS 2 build and is off by default ([its status](docs/native_capture_promotion_gate.md)).

## How it works

<picture><source media="(prefers-color-scheme: dark)" srcset="docs/figures/flow-dark.svg"><img src="docs/figures/flow-light.svg" alt="A running robot feeds seven detectors, a recorded bag the silent-topic check. Both end in an incident bundle, which an engineer reads and which gives the preflight check its rules."></picture>

The seven detectors watch a running robot. A recorded bag is checked for silent topics and ends in the same kind of report.

## Run it

No robot or ROS 2 needed, only Python 3.10:

```bash
git clone https://github.com/yusufdxb/BlackBoxRS.git && cd BlackBoxRS
python3 -m venv .venv && .venv/bin/pip install -e .
```

Read the report from the picture, then turn a recorded failure into a blocked launch:

```bash
.venv/bin/robot-blackbox incident show \
    examples/incidents/inc_real_hw_bag_pose_dropout
.venv/bin/python examples/demo_replay_prevention_loop.py
```

The second command uses a small generated recording and a simulated ROS graph. For your own robot: [setup and commands](docs/DEVELOPMENT.md#use-it-on-a-robot).

## Evidence

[Results on the GO2 recording](docs/RESULTS.md) · [Validation and limitations](docs/VALIDATION.md) · [Detector error rates](docs/DETECTOR_CHARACTERISTICS.md) · [Architecture](docs/ARCHITECTURE.md) · [Runtime guard, experimental](docs/TELEMETRY_RUNTIME_GUARD.md) · [All documents](docs/README.md)

MIT license.
