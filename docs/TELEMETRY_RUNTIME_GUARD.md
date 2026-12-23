# Telemetry Runtime Guard Boundary

The telemetry runtime guard is a bounded local ROS 2 launch guard. Its validated
classification is `LOCAL_SEMANTIC_REPEAT_PREVENTION_VALIDATED`.

> In a bounded local ROS 2 evaluation, BlackBoxRS derived a telemetry-health contract from genuine GO2 bag evidence and prevented selected semantic arrival-liveness failures while admitting selected nearby healthy conditions. The hardened guard rejected topic remapping, mismatched declared context labels, trusted-evidence tampering, and unsupported dependent-process escape within its documented Linux process model. It enforces exact topic type and compatible QoS. Thresholds remain session-derived and require multi-session and live-robot validation.

## Telemetry contract

The guard qualifies and monitors one fully qualified topic using:

- exact caller-declared context label;
- exact resolved topic and message type;
- compatible QoS;
- arrival freshness;
- a hard minimum-rate boundary over arrival intervals;
- monotonic header timestamp progress.

The 15.0 Hz minimum is a hard boundary. A measured rate below 15.0 Hz fails.
A measured rate equal to or above 15.0 Hz passes the rate check. A 1e-9 Hz
numeric tolerance prevents binary floating-point representation from moving an
otherwise exact 15.0 Hz schedule below the mathematical boundary.

This contract does not inspect pose values or claim semantic pose freshness.
Old timestamps that arrive live and continue increasing satisfy the header
progress check. Frozen or reset ROS time fails when the header stops exceeding
its previous high-water mark for the configured timeout. Wall-clock changes do
not affect enforcement because arrival timing uses the monotonic clock.
The runtime guard does not scale arrival timing to ROS simulated time or
accelerated replay. Those modes require separate offline replay validation and
are outside this local runtime contract.

The declared context label is compared exactly with the label embedded in the
approved rule. It does not verify the actual robot, host, deployment, DDS graph,
or ROS domain. Compatible traffic in another ROS domain can qualify when the
caller supplies the same label, so independently verified environment identity
is outside this guard's guarantee.

## Multiple publishers

The declared behavior is `aggregate_topic`. Traffic from all compatible
publishers on the topic is combined. The topic can remain healthy when one
publisher is stale or disappears if another compatible publisher sustains the
contract. This does not protect, identify, or attest to a specific producer.

## Process model

The guard supports Linux only. It launches a supervisor as a new session and
process-group leader. The supervisor owns one synchronous foreground command
and its descendants while they remain in that session and process group. It
acts as a child subreaper and applies `SIGTERM`, followed by `SIGKILL` when
needed, before reaping adopted descendants.

The following behaviors are outside the supported command model and are
rejected when observed:

- creation of another process group;
- `setsid()` or another session escape;
- a foreground command exiting while background descendants remain;
- double-fork backgrounding;
- daemonization.

These violations exit with code 125 after cleanup. A dependent launch failure
exits with code 127. Linux cgroup ownership is not used. Cleanup is not claimed
for a process that escapes `/proc` visibility or the process namespace, or
when the supervisor itself is terminated with an uncatchable signal.

## Provenance boundary

Runtime adoption and enforcement separate three properties:

- Traceability: the rule resolves to one finalized incident, trigger, source
  event, topic, and healthy evidence record.
- Integrity: the canonical bag-manifest-v2 file records, metadata, evidence
  content, selected thresholds, rule content, and their recorded hashes must
  match. The bag manifest records each normalized path, role, size, file hash,
  storage relationship, and total size.
- Trusted local approval: the operator supplies the exact trusted rule
  fingerprint and the runtime rule must match it.

The trusted fingerprint is a local pin. There is no signature identity model,
certificate chain, or cryptographic-authenticity claim.

## Startup limit

The startup grace is derived from the recorded session: 0.5 seconds for the GO2
contract. The clock starts before the guard creates its own ROS node, so node
setup and DDS discovery both use up that time. If they take longer, the guard
blocks a healthy stream. The reason is then `no_publisher`, although a publisher
exists, or `startup_timeout` if it was discovered but its first message was late.
The guard cannot tell "not discovered yet" from "not there". This fails closed: the
dependent is never started. Treat `no_publisher` right after launch as a reason
to check the graph, not as proof that the publisher is missing.

The freshness limit applies from the first message. Right after discovery DDS can
deliver a few held-back messages at once and then pause again, although the
publisher never stopped. If that pause exceeds the stale timeout (0.15 seconds
for the GO2 contract), the guard reports `stale` for a healthy stream. Seen on a
loaded machine with a reliable publisher of queue depth 10: 8 of 50 launches in
one series and 4 of 50 in another, against 0 of 100 with depth 1. Without load
it was 0 of 25 for each.

The measured rate is the rate at which the guard receives messages, not the rate
at which they are sent. The guard's queue holds one message, as in the recorded
contract. If the guard gets too little CPU time to read each message before the
next one arrives, the older one can be lost, and the rate looks lower than it is.
In the worst of 48 instrumented launches on a machine short of CPU, 20 messages
per second were sent and 16.5 received. It can be much worse: in another run
under load the guard measured 4.5 Hz from a publisher set to 20 Hz. That run did
not record what was really sent, and it is unexplained. The GO2 contract blocks
below 15, so a machine under heavy load can make the guard report `below_rate`
for a healthy stream.

`stale` and `below_rate` are not only launch refusals. They apply during
supervision too, so a false one stops a dependent that is already running. Plan
for that stop if stopping the dependent has consequences of its own.

The ROS tests and the public demo use a contract with a 15 second grace, which
makes their verdicts much less dependent on discovery speed. It is no guarantee:
under heavy load, two simultaneous runs reported `no_publisher` even after 15
seconds. That was not reproduced and is unexplained. ROS tests that are not about
freshness also use a longer stale timeout. Separate tests cover the 0.5 second
grace and the 0.15 second freshness limit.

## Timing boundary

Qualification time and supervision time are independent. Each invocation first
invalidates any prior consumable result, then atomically writes a `starting`
record with a unique run ID. An interruption during that initial write can leave
no result at the public path, but cannot expose the prior result as current.
Prelaunch refusals and unexpected failures atomically replace the starting
record; readers can require the expected run ID. Supervision begins
only after the dependent launches. A zero monitor duration launches and then
immediately stops the dependent. With no monitor duration, supervision
continues until telemetry failure or natural dependent exit. Result files are
written atomically and contain timestamps for guard start, qualification start
and completion, dependent launch, supervision start and end, dependent exit,
enforcement, and completion.

## Summary: stopping a program when its data stops (experimental)

The runtime guard starts a program only when a topic it depends on is healthy, and stops it when messages stop arriving, come too slowly, or carry timestamps that no longer advance. The limits for one topic were derived from the GO2 recording. In a desktop ROS 2 test with selected cases, the guard admitted 6 of 6 healthy conditions and blocked 7 of 7 faulty ones.

It checks that data arrives, not that it is correct, and it cannot tell which robot the data comes from. The limits come from a single session, and it has never guarded a live robot.

**Evidence status: stale.** The run on the GO2 recording was made at commit `ec6a902`. The code has changed since, and the run has not been repeated. Exact scope: [guard boundary](TELEMETRY_RUNTIME_GUARD.md); results: [report](EXPERIENCE_DERIVED_RUNTIME_CONTRACTS.md#11-results).
