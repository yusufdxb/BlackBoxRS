# Changelog

## Unreleased

### Upgrade notes

- Two frequency detector settings that used to load are now refused with a
  `ConfigError`: `tolerance_percent` outside 0 to 100, and
  `min_consecutive_samples` below 1. Use 100 to never fire. A value of 0 or less
  for `min_consecutive_samples` behaved like 1, so set 1.
- `recovery_tolerance_percent` is new and optional. It defaults to half of
  `tolerance_percent` and must be smaller than it. The frequency detector now
  reports a fault once, then waits for the rate to recover.

### Fixed

- Native capture: an incident trigger still queued when shutdown ran out of time,
  or when storage failed, was lost without being reported. It now gets its
  incident within `shutdown.incident_budget_ms` (new, default 1000), or is counted
  in `trigger_intent_lost`. `capture.json` has a new field, `cutoff_triggers`.
  Stopping can take longer on a disk slower than about 100 ms per write; see
  "Stop time on a slow disk" in `docs/native_capture_failure_model.md`.
- Native capture: `FINAL_STATUS` is logged as an error when the stop was not
  clean. It was always logged as info, also when tier 0 messages were lost.
