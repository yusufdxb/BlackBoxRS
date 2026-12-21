#!/usr/bin/env python3
"""Offline/simulated demo: PHM + HELIX -> BlackBoxRS flight-recorder bundle.

Records paired PHM advisory verdicts (`phm.advisory.v1`) and HELIX supervision
trace events (`helix.supervision.v1`) into a tamper-evident BlackBoxRS incident
bundle and verifies deterministic replay.
"""

from __future__ import annotations

import argparse
import json
import tempfile
from pathlib import Path

from blackboxrs.interop import (
    HELIX_SUPERVISION_SCHEMA,
    PHM_ADVISORY_SCHEMA,
    load_helix_jsonl,
    load_phm_jsonl,
    parse_helix_record,
    parse_phm_record,
    record_interop_bundle,
    verify_deterministic_replay,
)


def default_demo_streams() -> tuple[list[dict], list[dict]]:
    """Paired synthetic offline PHM advisory + HELIX supervision scenario."""
    phm = [
        {
            "schema_version": PHM_ADVISORY_SCHEMA,
            "timestamp": 100.0,
            "policy_id": "go2_walk_v3",
            "verdict": "HEALTHY",
            "confidence": 0.99,
            "drift_score": 0.12,
            "reason": "nominal policy health",
            "advisory_only": True,
        },
        {
            "schema_version": PHM_ADVISORY_SCHEMA,
            "timestamp": 103.0,
            "policy_id": "go2_walk_v3",
            "verdict": "DEGRADED",
            "confidence": 0.93,
            "drift_score": 4.25,
            "reason": "sustained policy drift (3/3)",
            "advisory_only": True,
        },
        {
            "schema_version": PHM_ADVISORY_SCHEMA,
            "timestamp": 108.5,
            "policy_id": "go2_walk_v3",
            "verdict": "HEALTHY",
            "confidence": 0.98,
            "drift_score": 0.18,
            "reason": "policy stabilized",
            "advisory_only": True,
        },
        {
            "schema_version": PHM_ADVISORY_SCHEMA,
            "timestamp": 110.0,
            "policy_id": "go2_walk_v3",
            "verdict": "CRITICAL",
            "confidence": 0.99,
            "drift_score": 9.80,
            "reason": "out-of-distribution policy collapse",
            "advisory_only": True,
        },
        {
            "schema_version": PHM_ADVISORY_SCHEMA,
            "timestamp": 114.0,
            "policy_id": "go2_walk_v3",
            "verdict": "HEALTHY",
            "confidence": 0.97,
            "drift_score": 0.22,
            "reason": "stream recovered; awaiting operator release",
            "advisory_only": True,
        },
    ]
    helix = [
        {
            "schema_version": HELIX_SUPERVISION_SCHEMA,
            "execution_mode": "simulated_offline",
            "timestamp": 100.0,
            "policy_id": "go2_walk_v3",
            "phm_verdict": "HEALTHY",
            "drift_score": 0.12,
            "confidence": 0.99,
            "state_before": "IDLE",
            "state_after": "IDLE",
            "fault_type": None,
            "fault_severity": 0,
            "rule_matched": None,
            "suggested_action": None,
            "envelope_status": None,
            "simulated_hold": False,
            "reason": "nominal policy health",
        },
        {
            "schema_version": HELIX_SUPERVISION_SCHEMA,
            "execution_mode": "simulated_offline",
            "timestamp": 103.0,
            "policy_id": "go2_walk_v3",
            "phm_verdict": "DEGRADED",
            "drift_score": 4.25,
            "confidence": 0.93,
            "state_before": "IDLE",
            "state_after": "STOP_AND_HOLD",
            "fault_type": "ANOMALY",
            "fault_severity": 2,
            "rule_matched": "R1",
            "suggested_action": "STOP_AND_HOLD",
            "envelope_status": "ACCEPTED",
            "simulated_hold": True,
            "reason": "action STOP_AND_HOLD accepted",
        },
        {
            "schema_version": HELIX_SUPERVISION_SCHEMA,
            "execution_mode": "simulated_offline",
            "timestamp": 108.5,
            "policy_id": "go2_walk_v3",
            "phm_verdict": "HEALTHY",
            "drift_score": 0.18,
            "confidence": 0.98,
            "state_before": "STOP_AND_HOLD",
            "state_after": "IDLE",
            "fault_type": None,
            "fault_severity": 0,
            "rule_matched": "R2",
            "suggested_action": "RESUME",
            "envelope_status": "ACCEPTED",
            "simulated_hold": False,
            "reason": "action RESUME accepted",
        },
        {
            "schema_version": HELIX_SUPERVISION_SCHEMA,
            "execution_mode": "simulated_offline",
            "timestamp": 110.0,
            "policy_id": "go2_walk_v3",
            "phm_verdict": "CRITICAL",
            "drift_score": 9.80,
            "confidence": 0.99,
            "state_before": "IDLE",
            "state_after": "STOP_AND_HOLD",
            "fault_type": "LOG_PATTERN",
            "fault_severity": 3,
            "rule_matched": "R3",
            "suggested_action": "STOP_AND_HOLD",
            "envelope_status": "ACCEPTED",
            "simulated_hold": True,
            "reason": "action STOP_AND_HOLD accepted",
        },
        {
            "schema_version": HELIX_SUPERVISION_SCHEMA,
            "execution_mode": "simulated_offline",
            "timestamp": 115.0,
            "policy_id": "operator",
            "phm_verdict": "OPERATOR_RELEASE",
            "drift_score": 0.0,
            "confidence": 1.0,
            "state_before": "STOP_AND_HOLD",
            "state_after": "IDLE",
            "fault_type": None,
            "fault_severity": 0,
            "rule_matched": "OPERATOR_RELEASE",
            "suggested_action": "RESUME",
            "envelope_status": "ACCEPTED",
            "simulated_hold": False,
            "reason": "operator 'sim_operator' release: action RESUME accepted",
        },
    ]
    return phm, helix


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--phm-jsonl", type=Path, default=None)
    parser.add_argument("--helix-jsonl", type=Path, default=None)
    parser.add_argument("--output-dir", type=Path, default=None)
    args = parser.parse_args(argv)

    if args.phm_jsonl is not None:
        phm_records = load_phm_jsonl(args.phm_jsonl)
    else:
        raw_phm, _ = default_demo_streams()
        phm_records = [parse_phm_record(r) for r in raw_phm]

    if args.helix_jsonl is not None:
        helix_records = load_helix_jsonl(args.helix_jsonl)
    else:
        _, raw_helix = default_demo_streams()
        helix_records = [parse_helix_record(r) for r in raw_helix]

    if args.output_dir is not None:
        work_root = args.output_dir
        work_root.mkdir(parents=True, exist_ok=True)
        summary = record_interop_bundle(
            phm_records,
            helix_records,
            log_dir=work_root / "logs",
            incidents_dir=work_root / "incidents",
        )
        replay = verify_deterministic_replay(summary.bundle_dir)
    else:
        with tempfile.TemporaryDirectory(prefix="blackboxrs_interop_") as tmp:
            work_root = Path(tmp)
            summary = record_interop_bundle(
                phm_records,
                helix_records,
                log_dir=work_root / "logs",
                incidents_dir=work_root / "incidents",
            )
            replay = verify_deterministic_replay(summary.bundle_dir)

    print(
        json.dumps(
            {
                "incident_id": summary.incident_id,
                "validation_state": summary.validation_state,
                "manifest_sha256": summary.manifest_sha256,
                "triggers_promoted": summary.triggers_promoted,
                "replay": replay.to_dict(),
            },
            indent=2,
            sort_keys=True,
        )
    )
    return 0 if (replay.integrity_ok and replay.deterministic_match) else 1


if __name__ == "__main__":
    raise SystemExit(main())
