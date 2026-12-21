"""Offline/simulated PHM + HELIX flight-recorder interoperability tests."""

from __future__ import annotations

import json
import subprocess
import sys
from pathlib import Path

import pytest

from blackboxrs.incident.api import render_report
from blackboxrs.interop import (
    HELIX_SUPERVISION_SCHEMA,
    PHM_ADVISORY_SCHEMA,
    InteropParseError,
    load_helix_jsonl,
    load_phm_jsonl,
    parse_helix_record,
    parse_phm_record,
    record_interop_bundle,
    verify_deterministic_replay,
)

REPO_ROOT = Path(__file__).resolve().parents[2]


def _sample_phm() -> list[dict]:
    return [
        {
            "schema_version": PHM_ADVISORY_SCHEMA,
            "timestamp": 10.0,
            "policy_id": "go2_walk_v3",
            "verdict": "HEALTHY",
            "confidence": 0.99,
            "drift_score": 0.1,
            "reason": "nominal",
            "advisory_only": True,
        },
        {
            "schema_version": PHM_ADVISORY_SCHEMA,
            "timestamp": 12.0,
            "policy_id": "go2_walk_v3",
            "verdict": "CRITICAL",
            "confidence": 0.98,
            "drift_score": 8.5,
            "reason": "ood collapse",
            "advisory_only": True,
        },
        {
            "schema_version": PHM_ADVISORY_SCHEMA,
            "timestamp": 16.0,
            "policy_id": "go2_walk_v3",
            "verdict": "HEALTHY",
            "confidence": 0.97,
            "drift_score": 0.2,
            "reason": "recovered",
            "advisory_only": True,
        },
    ]


def _sample_helix() -> list[dict]:
    return [
        {
            "schema_version": HELIX_SUPERVISION_SCHEMA,
            "execution_mode": "simulated_offline",
            "timestamp": 10.0,
            "policy_id": "go2_walk_v3",
            "phm_verdict": "HEALTHY",
            "drift_score": 0.1,
            "confidence": 0.99,
            "state_before": "IDLE",
            "state_after": "IDLE",
            "fault_type": None,
            "fault_severity": 0,
            "rule_matched": None,
            "suggested_action": None,
            "envelope_status": None,
            "simulated_hold": False,
            "reason": "nominal",
        },
        {
            "schema_version": HELIX_SUPERVISION_SCHEMA,
            "execution_mode": "simulated_offline",
            "timestamp": 12.0,
            "policy_id": "go2_walk_v3",
            "phm_verdict": "CRITICAL",
            "drift_score": 8.5,
            "confidence": 0.98,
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
            "timestamp": 17.0,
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
            "reason": "operator 'op1' release: action RESUME accepted",
        },
    ]


def test_parsers_reject_invalid_and_non_finite_records():
    with pytest.raises(InteropParseError):
        parse_phm_record({"timestamp": 1.0, "policy_id": "p", "verdict": "UNKNOWN"})
    with pytest.raises(InteropParseError):
        parse_phm_record(
            {"timestamp": float("nan"), "policy_id": "p", "verdict": "HEALTHY"}
        )
    with pytest.raises(InteropParseError):
        parse_phm_record(
            {"timestamp": 1.0, "policy_id": "p", "verdict": "HEALTHY", "confidence": 1.5}
        )
    with pytest.raises(InteropParseError):
        parse_helix_record({"timestamp": 1.0, "policy_id": "p", "simulated_hold": "yes"})


def test_record_and_deterministic_replay_roundtrip(tmp_path: Path):
    phm_file = tmp_path / "phm.jsonl"
    helix_file = tmp_path / "helix.jsonl"
    phm_file.write_text(
        "\n".join(json.dumps(r) for r in _sample_phm()) + "\n", encoding="utf-8"
    )
    helix_file.write_text(
        "\n".join(json.dumps(r) for r in _sample_helix()) + "\n", encoding="utf-8"
    )

    phm_records = load_phm_jsonl(phm_file)
    helix_records = load_helix_jsonl(helix_file)
    summary = record_interop_bundle(
        phm_records,
        helix_records,
        log_dir=tmp_path / "logs",
        incidents_dir=tmp_path / "incidents",
    )

    assert summary.validation_state == "valid_finalized"
    assert summary.phm_records_ingested == 3
    assert summary.helix_records_ingested == 3
    assert summary.triggers_promoted == 2  # PHM CRITICAL + HELIX STOP_AND_HOLD

    # Report renders cleanly over the verified bundle.
    report = render_report(summary.bundle_dir)
    assert "phm_advisory" in report or "helix_supervisor" in report

    # Deterministic replay passes and reproduces identical SHA-256 across calls.
    replay1 = verify_deterministic_replay(summary.bundle_dir)
    replay2 = verify_deterministic_replay(summary.bundle_dir)
    assert replay1.integrity_ok is True
    assert replay1.deterministic_match is True
    assert replay1.replay_digest_sha256 == replay2.replay_digest_sha256
    assert replay1.phm_events == 3
    assert replay1.helix_events == 3
    assert replay1.critical_verdicts == 1
    assert replay1.stop_holds_asserted == 1
    assert replay1.resumes_accepted == 1
    assert replay1.operator_releases == 1
    assert replay1.final_state == "IDLE"
    assert replay1.final_simulated_hold is False


def test_tampered_bundle_fails_closed_during_replay(tmp_path: Path):
    phm_records = [parse_phm_record(r) for r in _sample_phm()]
    helix_records = [parse_helix_record(r) for r in _sample_helix()]
    summary = record_interop_bundle(
        phm_records,
        helix_records,
        log_dir=tmp_path / "logs",
        incidents_dir=tmp_path / "incidents",
    )

    # Tamper with evidence/events.jsonl after finalization.
    events_path = summary.bundle_dir / "evidence" / "events.jsonl"
    events_path.write_text(
        events_path.read_text(encoding="utf-8") + "\n", encoding="utf-8"
    )

    replay = verify_deterministic_replay(summary.bundle_dir)
    assert replay.integrity_ok is False
    assert replay.deterministic_match is False
    assert replay.errors


def test_demo_script_runs_end_to_end(tmp_path: Path):
    out_dir = tmp_path / "demo_out"
    proc = subprocess.run(
        [
            sys.executable,
            str(REPO_ROOT / "examples" / "demo_phm_helix_flight_recorder.py"),
            "--output-dir",
            str(out_dir),
        ],
        capture_output=True,
        text=True,
        check=True,
        timeout=30,
    )
    payload = json.loads(proc.stdout)
    assert payload["validation_state"] == "valid_finalized"
    assert payload["replay"]["integrity_ok"] is True
    assert payload["replay"]["deterministic_match"] is True
    assert payload["replay"]["stop_holds_asserted"] == 2
    assert payload["replay"]["resumes_accepted"] == 2
    assert payload["replay"]["operator_releases"] == 1
