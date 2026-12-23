# Validation

Evidence for each component, with the environment it was observed in. Replay results are detailed in [RESULTS.md](RESULTS.md).

| Component | Evidence | Environment |
|---|---|---|
| Offline bag replay and `DeadTopicDetector` | Clean replay of a real GO2 `rosbag2` recording (about 94k messages, 330 s, zero anomalies); injected `/utlidar/robot_pose` dropout detected at 3.0 s; bundle in `examples/incidents/inc_real_hw_bag_pose_dropout/` | Recorded GO2 bag, replayed offline |
| Observer mode | `tests/integration/test_observer_live.py` fires `anomaly.dead_topic` over DDS within the test's 8 s deadline, with a 1.5 s dead-topic timeout | Docker ROS 2 Humble CI job |
| Seven detectors | FPR/TPR per detector in `docs/DETECTOR_CHARACTERISTICS.md` | Deterministic synthetic event stream |
| Event bus, writer, pipeline throughput | `docs/BENCHMARKS.md`, plus a benchmark regression gate | x86_64 workstation and GitHub-hosted CI |
| Test suite | Lint, unit and integration tests; native GoogleTest, sanitizer, fuzz and bag-fidelity jobs | CI on Python 3.10 / 3.11 / 3.12, ROS 2 Humble |

## Tests and CI

- CI runs on every pull request and on `main`: lint and tests on Python 3.10 / 3.11 / 3.12, a benchmark regression gate, a detector false-positive check, a live ROS 2 Humble Docker job, and the native jobs (GCC, Clang, ASan, UBSan, format, fuzz smoke, Python interoperability, bag fidelity on two DDS implementations).
- Local run on 2026-12-21 with ROS 2 Humble, the native package and `mcap` installed: **861 passed, 1 skipped** (it needs a private robot recording), and 225 native tests with 0 failures and 31 skipped. Hosted Python runners have no ROS or `mcap`, so they skip more.
- **Observer mode, end to end.** `tests/integration/test_observer_live.py` boots a real rclpy publisher and asserts an observer-role daemon fires `anomaly.dead_topic` over DDS within an 8 s deadline after the publisher goes quiet (the 5 s in the original wording was the publish phase; the test's deadline is 8.0 s), inside the Docker Humble CI job.

## Limitations

The full list, as in the README.

- Capture is single-host: one daemon (or one observer) describes one host per bundle. The bundle format is forward-compatible with multi-host capture. A web dashboard is out of scope.
- Real-robot evidence is offline replay of a recorded GO2 bag, run off to the side of the robot's stack rather than inside its control loop. Detector FPR and TPR are measured on a synthetic stream (see `docs/DETECTOR_CHARACTERISTICS.md`).
- Likely-cause weights are hand-calibrated (`blackboxrs/incident/cause.py:76-84`). Confidence below 0.5 carries an explicit caveat in the report.

## Limitations in brief

- Real-robot evidence is offline replay of one GO2 recording. The recording is private; the 20 s example incident is included.
- One daemon describes one host.
- Detector false-alarm and detection rates are measured on synthetic events ([docs/DETECTOR_CHARACTERISTICS.md](DETECTOR_CHARACTERISTICS.md)).
- Likely-cause weights are set by hand. A confidence below 0.5 carries a warning in the report.
