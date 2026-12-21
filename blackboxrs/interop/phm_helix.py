"""Offline/simulated PHM + HELIX flight-recorder ingestion and replay.

Provides strict, decoupled ingestion of Policy Health Monitor (PHM) advisory
verdicts (``phm.advisory.v1``) and HELIX supervision trace events
(``helix.supervision.v1``) into BlackBoxRS flight-recorder incident bundles,
followed by tamper-checked deterministic replay verification.

No runtime dependency on PHM binaries, HELIX packages, or ROS 2.
All records carry explicit provenance so offline/simulated traces are never
confused with live physical hardware captures.
"""

from __future__ import annotations

import hashlib
import json
import math
from dataclasses import asdict, dataclass, field
from datetime import datetime, timedelta, timezone
from pathlib import Path
from typing import Any, Iterable, Sequence

from blackboxrs.core.config import BlackBoxConfig
from blackboxrs.core.schemas import BlackBoxEvent
from blackboxrs.incident.builder import IncidentBuilder
from blackboxrs.incident.bundle import BundleReader, validate_bundle_path
from blackboxrs.logging.writer import RotatingJsonlWriter

PHM_ADVISORY_SCHEMA = "phm.advisory.v1"
HELIX_SUPERVISION_SCHEMA = "helix.supervision.v1"

_HEALTHY_VERDICTS = frozenset({"HEALTHY", "NOMINAL", "OK", "PASS"})
_DEGRADED_VERDICTS = frozenset({"WARN", "WARNING", "DEGRADED", "CAUTION"})
_CRITICAL_VERDICTS = frozenset({"CRITICAL", "UNSAFE", "FAULT", "FAIL", "EMERGENCY"})

_DEFAULT_EPOCH_BASE = datetime(2026, 1, 1, tzinfo=timezone.utc)


class InteropParseError(ValueError):
    """Raised when an incoming PHM or HELIX record fails strict validation."""


@dataclass(frozen=True)
class PhmAdvisoryRecord:
    """Validated Policy Health Monitor advisory verdict."""

    timestamp: datetime
    raw_timestamp: float
    policy_id: str
    verdict: str  # HEALTHY | DEGRADED | CRITICAL
    raw_verdict: str
    confidence: float = 1.0
    drift_score: float = 0.0
    reason: str = ""
    advisory_only: bool = True
    metrics: dict[str, float] = field(default_factory=dict)
    schema_version: str = PHM_ADVISORY_SCHEMA


@dataclass(frozen=True)
class HelixSupervisionRecord:
    """Validated HELIX supervision trace event."""

    timestamp: datetime
    raw_timestamp: float
    execution_mode: str
    policy_id: str
    phm_verdict: str
    drift_score: float
    confidence: float
    state_before: str
    state_after: str
    fault_type: str | None
    fault_severity: int
    rule_matched: str | None
    suggested_action: str | None
    envelope_status: str | None
    simulated_hold: bool
    reason: str
    schema_version: str = HELIX_SUPERVISION_SCHEMA


@dataclass(frozen=True)
class InteropBundleSummary:
    """Summary returned after recording PHM + HELIX streams into a bundle."""

    bundle_dir: Path
    incident_id: str
    validation_state: str
    phm_records_ingested: int
    helix_records_ingested: int
    total_events_recorded: int
    triggers_promoted: int
    manifest_sha256: str


@dataclass(frozen=True)
class ReplayVerificationResult:
    """Result of deterministic replay verification over a recorded bundle."""

    bundle_dir: Path
    integrity_ok: bool
    validation_state: str
    replayed_events: int
    phm_events: int
    helix_events: int
    critical_verdicts: int
    stop_holds_asserted: int
    resumes_accepted: int
    operator_releases: int
    final_state: str | None
    final_simulated_hold: bool
    replay_digest_sha256: str
    deterministic_match: bool
    errors: tuple[str, ...] = ()

    def to_dict(self) -> dict[str, Any]:
        payload = asdict(self)
        payload["bundle_dir"] = str(self.bundle_dir)
        payload["errors"] = list(self.errors)
        return payload


def _require_finite(name: str, value: Any) -> float:
    try:
        out = float(value)
    except (TypeError, ValueError) as exc:
        raise InteropParseError(f"field '{name}' must be numeric, got {value!r}") from exc
    if not math.isfinite(out):
        raise InteropParseError(f"field '{name}' must be finite, got {value!r}")
    return out


def _parse_timestamp(value: Any, *, base_time: datetime) -> tuple[datetime, float]:
    if isinstance(value, (int, float)):
        secs = _require_finite("timestamp", value)
        # Treat large values (>= 1e9) as Unix epoch seconds; smaller values as
        # monotonic/scenario seconds offset from base_time so offline streams
        # produce deterministic UTC timestamps.
        if secs >= 1_000_000_000.0:
            return datetime.fromtimestamp(secs, tz=timezone.utc), secs
        return base_time + timedelta(seconds=secs), secs
    if isinstance(value, str) and value.strip():
        text = value.strip()
        try:
            dt = datetime.fromisoformat(text.replace("Z", "+00:00"))
        except ValueError as exc:
            raise InteropParseError(f"invalid ISO timestamp: {value!r}") from exc
        if dt.tzinfo is None:
            dt = dt.replace(tzinfo=timezone.utc)
        dt_utc = dt.astimezone(timezone.utc)
        return dt_utc, dt_utc.timestamp()
    raise InteropParseError(f"missing or invalid 'timestamp': {value!r}")


def parse_phm_record(
    record: dict[str, Any], *, base_time: datetime = _DEFAULT_EPOCH_BASE
) -> PhmAdvisoryRecord:
    """Strictly validate and normalize one PHM advisory verdict dictionary."""
    if not isinstance(record, dict):
        raise InteropParseError(
            f"PHM record must be an object, got {type(record).__name__}"
        )
    raw_ts = record.get("timestamp", record.get("ts"))
    dt, raw_secs = _parse_timestamp(raw_ts, base_time=base_time)

    policy_id = str(record.get("policy_id", record.get("source", ""))).strip()
    if not policy_id:
        raise InteropParseError("missing required 'policy_id' (or 'source')")

    raw_verdict_val = record.get("verdict", record.get("state", record.get("status")))
    if raw_verdict_val is None or not str(raw_verdict_val).strip():
        raise InteropParseError("missing required 'verdict'")
    raw_verdict = str(raw_verdict_val).strip().upper()
    if raw_verdict in _HEALTHY_VERDICTS:
        norm = "HEALTHY"
    elif raw_verdict in _DEGRADED_VERDICTS:
        norm = "DEGRADED"
    elif raw_verdict in _CRITICAL_VERDICTS:
        norm = "CRITICAL"
    else:
        raise InteropParseError(f"unrecognized PHM verdict: {raw_verdict!r}")

    confidence = _require_finite("confidence", record.get("confidence", 1.0))
    if not (0.0 <= confidence <= 1.0):
        raise InteropParseError(f"confidence must be in [0.0, 1.0], got {confidence}")
    drift_score = _require_finite(
        "drift_score", record.get("drift_score", record.get("score", 0.0))
    )

    raw_metrics = record.get("metrics") or {}
    if not isinstance(raw_metrics, dict):
        raise InteropParseError("'metrics' must be an object")
    metrics = {str(k): _require_finite(f"metrics.{k}", v) for k, v in raw_metrics.items()}

    return PhmAdvisoryRecord(
        timestamp=dt,
        raw_timestamp=raw_secs,
        policy_id=policy_id,
        verdict=norm,
        raw_verdict=raw_verdict,
        confidence=confidence,
        drift_score=drift_score,
        reason=str(record.get("reason", record.get("detail", ""))),
        advisory_only=bool(record.get("advisory_only", True)),
        metrics=metrics,
        schema_version=str(record.get("schema_version", PHM_ADVISORY_SCHEMA)),
    )


def parse_helix_record(
    record: dict[str, Any], *, base_time: datetime = _DEFAULT_EPOCH_BASE
) -> HelixSupervisionRecord:
    """Strictly validate one HELIX supervision trace dictionary."""
    if not isinstance(record, dict):
        raise InteropParseError(
            f"HELIX record must be an object, got {type(record).__name__}"
        )
    dt, raw_secs = _parse_timestamp(record.get("timestamp"), base_time=base_time)

    policy_id = str(record.get("policy_id", "")).strip()
    if not policy_id:
        raise InteropParseError("missing required 'policy_id'")
    state_before = str(record.get("state_before", "")).strip()
    state_after = str(record.get("state_after", "")).strip()
    if not state_before or not state_after:
        raise InteropParseError("missing required 'state_before' / 'state_after'")

    confidence = _require_finite("confidence", record.get("confidence", 1.0))
    if not (0.0 <= confidence <= 1.0):
        raise InteropParseError(f"confidence must be in [0.0, 1.0], got {confidence}")
    drift_score = _require_finite("drift_score", record.get("drift_score", 0.0))

    raw_sev = record.get("fault_severity", 0)
    if not isinstance(raw_sev, int) or isinstance(raw_sev, bool) or raw_sev < 0:
        raise InteropParseError(f"fault_severity must be a non-negative int, got {raw_sev!r}")

    sim_hold = record.get("simulated_hold")
    if not isinstance(sim_hold, bool):
        raise InteropParseError(f"simulated_hold must be a boolean, got {sim_hold!r}")

    return HelixSupervisionRecord(
        timestamp=dt,
        raw_timestamp=raw_secs,
        execution_mode=str(record.get("execution_mode", "simulated_offline")),
        policy_id=policy_id,
        phm_verdict=str(record.get("phm_verdict", "")).strip().upper(),
        drift_score=drift_score,
        confidence=confidence,
        state_before=state_before,
        state_after=state_after,
        fault_type=None if record.get("fault_type") is None else str(record["fault_type"]),
        fault_severity=raw_sev,
        rule_matched=(
            None if record.get("rule_matched") is None else str(record["rule_matched"])
        ),
        suggested_action=(
            None
            if record.get("suggested_action") is None
            else str(record["suggested_action"])
        ),
        envelope_status=(
            None
            if record.get("envelope_status") is None
            else str(record["envelope_status"])
        ),
        simulated_hold=sim_hold,
        reason=str(record.get("reason", "")),
        schema_version=str(record.get("schema_version", HELIX_SUPERVISION_SCHEMA)),
    )


def load_phm_jsonl(
    path: Path, *, base_time: datetime = _DEFAULT_EPOCH_BASE
) -> list[PhmAdvisoryRecord]:
    """Load and validate a PHM advisory JSONL file."""
    out: list[PhmAdvisoryRecord] = []
    for lineno, line in enumerate(path.read_text(encoding="utf-8").splitlines(), start=1):
        stripped = line.strip()
        if not stripped:
            continue
        try:
            out.append(parse_phm_record(json.loads(stripped), base_time=base_time))
        except (json.JSONDecodeError, InteropParseError) as exc:
            raise InteropParseError(f"{path}:{lineno}: {exc}") from exc
    return out


def load_helix_jsonl(
    path: Path, *, base_time: datetime = _DEFAULT_EPOCH_BASE
) -> list[HelixSupervisionRecord]:
    """Load and validate a HELIX supervision trace JSONL file."""
    out: list[HelixSupervisionRecord] = []
    for lineno, line in enumerate(path.read_text(encoding="utf-8").splitlines(), start=1):
        stripped = line.strip()
        if not stripped:
            continue
        try:
            out.append(parse_helix_record(json.loads(stripped), base_time=base_time))
        except (json.JSONDecodeError, InteropParseError) as exc:
            raise InteropParseError(f"{path}:{lineno}: {exc}") from exc
    return out


def phm_record_to_events(rec: PhmAdvisoryRecord) -> list[BlackBoxEvent]:
    """Convert one PHM record into BlackBoxRS event(s) plus trigger on CRITICAL."""
    sev = {
        "HEALTHY": "info",
        "DEGRADED": "warning",
        "CRITICAL": "critical",
    }[rec.verdict]
    primary = BlackBoxEvent.phm_event(
        event_type="phm.advisory_verdict",
        timestamp=rec.timestamp,
        severity=sev,  # type: ignore[arg-type]
        data={
            "schema_version": rec.schema_version,
            "policy_id": rec.policy_id,
            "verdict": rec.verdict,
            "raw_verdict": rec.raw_verdict,
            "confidence": rec.confidence,
            "drift_score": rec.drift_score,
            "reason": rec.reason,
            "advisory_only": rec.advisory_only,
            "metrics": rec.metrics,
        },
        execution_mode="simulated_offline",
        raw_timestamp=rec.raw_timestamp,
    )
    events = [primary]
    if rec.verdict == "CRITICAL":
        events.append(
            BlackBoxEvent(
                timestamp=rec.timestamp,
                source="anomaly_engine",
                event_type="anomaly.phm_critical",
                severity="critical",
                data={
                    "detector": "phm_advisory",
                    "metric": f"phm/{rec.policy_id}/drift_score",
                    "value": rec.drift_score,
                    "threshold": 0.0,
                    "message": (
                        f"PHM CRITICAL verdict for '{rec.policy_id}': "
                        f"{rec.reason or 'policy unsafe'}"
                    ),
                },
                metadata={
                    "detector_class": "PhmAdvisoryBridge",
                    "target_subsystem": "external",
                    "execution_mode": "simulated_offline",
                    "policy_id": rec.policy_id,
                },
            )
        )
    return events


def helix_record_to_events(rec: HelixSupervisionRecord) -> list[BlackBoxEvent]:
    """Convert one HELIX supervision trace record into BlackBoxRS event(s)."""
    if rec.fault_severity >= 3 or (rec.simulated_hold and rec.suggested_action == "STOP_AND_HOLD"):
        sev = "critical" if rec.fault_severity >= 3 else "error"
    elif rec.fault_severity >= 1:
        sev = "warning"
    else:
        sev = "info"

    primary = BlackBoxEvent.helix_event(
        event_type="helix.supervision_trace",
        timestamp=rec.timestamp,
        severity=sev,  # type: ignore[arg-type]
        data={
            "schema_version": rec.schema_version,
            "execution_mode": rec.execution_mode,
            "policy_id": rec.policy_id,
            "phm_verdict": rec.phm_verdict,
            "drift_score": rec.drift_score,
            "confidence": rec.confidence,
            "state_before": rec.state_before,
            "state_after": rec.state_after,
            "fault_type": rec.fault_type,
            "fault_severity": rec.fault_severity,
            "rule_matched": rec.rule_matched,
            "suggested_action": rec.suggested_action,
            "envelope_status": rec.envelope_status,
            "simulated_hold": rec.simulated_hold,
            "reason": rec.reason,
        },
        execution_mode=rec.execution_mode,
        raw_timestamp=rec.raw_timestamp,
    )
    events = [primary]
    if rec.suggested_action == "STOP_AND_HOLD" and rec.envelope_status == "ACCEPTED":
        events.append(
            BlackBoxEvent(
                timestamp=rec.timestamp,
                source="anomaly_engine",
                event_type="anomaly.helix_stop_hold",
                severity=sev,  # type: ignore[arg-type]
                data={
                    "detector": "helix_supervisor",
                    "metric": f"helix/{rec.policy_id}/hold",
                    "value": 1.0,
                    "threshold": 0.5,
                    "message": (
                        f"HELIX {rec.rule_matched or 'RULE'} accepted STOP_AND_HOLD "
                        f"for '{rec.policy_id}': {rec.reason}"
                    ),
                },
                metadata={
                    "detector_class": "HelixSupervisionBridge",
                    "target_subsystem": "external",
                    "execution_mode": rec.execution_mode,
                    "rule_matched": rec.rule_matched,
                },
            )
        )
    return events


def record_interop_bundle(
    phm_records: Sequence[PhmAdvisoryRecord],
    helix_records: Sequence[HelixSupervisionRecord],
    *,
    log_dir: Path,
    incidents_dir: Path,
    title: str = "PHM + HELIX offline/simulated supervision flight record",
    tags: Iterable[str] = ("interop", "phm", "helix", "simulated_offline"),
) -> InteropBundleSummary:
    """Write PHM + HELIX events to a BlackBoxRS log slice and build a verified bundle."""
    if not phm_records and not helix_records:
        raise InteropParseError("at least one PHM or HELIX record is required")

    all_events: list[BlackBoxEvent] = []
    for rec in phm_records:
        all_events.extend(phm_record_to_events(rec))
    for rec in helix_records:
        all_events.extend(helix_record_to_events(rec))

    # Deterministic ordering: timestamp, then PHM before HELIX, then primary before trigger.
    source_rank = {"phm_advisory": 0, "helix_supervisor": 1, "anomaly_engine": 2}
    all_events.sort(
        key=lambda ev: (ev.timestamp, source_rank.get(ev.source, 9), ev.event_type)
    )

    log_dir.mkdir(parents=True, exist_ok=True)
    writer = RotatingJsonlWriter(log_dir=log_dir)
    try:
        for ev in all_events:
            writer.write(ev)
    finally:
        writer.close()

    window_start = all_events[0].timestamp - timedelta(seconds=1)
    window_end = all_events[-1].timestamp + timedelta(seconds=1)
    cfg = BlackBoxConfig(log_dir=str(log_dir))
    builder = IncidentBuilder(config=cfg, incidents_dir=incidents_dir)
    bundle_dir = builder.build(
        window_start,
        window_end,
        title=title,
        notes=(
            "Offline/simulated PHM advisory + HELIX supervision interoperability "
            "flight-recorder bundle. Not physical robot validation."
        ),
        tags=tuple(tags),
    )

    validation = validate_bundle_path(bundle_dir)
    if validation.state != "valid_finalized" or validation.errors:
        raise RuntimeError(
            f"Recorded bundle failed integrity validation: {validation.state} {validation.errors}"
        )

    reader = BundleReader(bundle_dir)
    incident = reader.load_incident()
    manifest_sha = hashlib.sha256(
        (bundle_dir / "manifest.json").read_bytes()
    ).hexdigest()
    return InteropBundleSummary(
        bundle_dir=bundle_dir,
        incident_id=incident.incident_id,
        validation_state=validation.state,
        phm_records_ingested=len(phm_records),
        helix_records_ingested=len(helix_records),
        total_events_recorded=len(all_events),
        triggers_promoted=len(reader.load_triggers()),
        manifest_sha256=manifest_sha,
    )


def _replay_pass(events: Sequence[BlackBoxEvent]) -> tuple[dict[str, Any], str]:
    """Execute one deterministic replay pass and compute its canonical SHA-256."""
    phm_count = 0
    helix_count = 0
    critical_verdicts = 0
    stop_holds = 0
    resumes = 0
    operator_releases = 0
    final_state: str | None = None
    final_hold = False
    canonical_rows: list[dict[str, Any]] = []

    prev_ts: datetime | None = None
    for ev in events:
        if prev_ts is not None and ev.timestamp < prev_ts:
            raise InteropParseError(
                f"non-monotonic event timestamp during replay: {ev.timestamp} < {prev_ts}"
            )
        prev_ts = ev.timestamp

        if ev.source == "phm_advisory":
            phm_count += 1
            verdict = str(ev.data.get("verdict", ""))
            if verdict == "CRITICAL":
                critical_verdicts += 1
            canonical_rows.append(
                {
                    "t": ev.timestamp.isoformat(),
                    "source": ev.source,
                    "policy_id": ev.data.get("policy_id"),
                    "verdict": verdict,
                    "drift_score": ev.data.get("drift_score"),
                }
            )
        elif ev.source == "helix_supervisor":
            helix_count += 1
            action = ev.data.get("suggested_action")
            status = ev.data.get("envelope_status")
            rule = ev.data.get("rule_matched")
            if action == "STOP_AND_HOLD" and status == "ACCEPTED":
                stop_holds += 1
            elif action == "RESUME" and status == "ACCEPTED":
                resumes += 1
                if rule == "OPERATOR_RELEASE":
                    operator_releases += 1
            final_state = str(ev.data.get("state_after", "")) or final_state
            final_hold = bool(ev.data.get("simulated_hold", False))
            canonical_rows.append(
                {
                    "t": ev.timestamp.isoformat(),
                    "source": ev.source,
                    "policy_id": ev.data.get("policy_id"),
                    "state_before": ev.data.get("state_before"),
                    "state_after": ev.data.get("state_after"),
                    "rule_matched": rule,
                    "suggested_action": action,
                    "envelope_status": status,
                    "simulated_hold": final_hold,
                }
            )

    digest = hashlib.sha256(
        json.dumps(canonical_rows, sort_keys=True, separators=(",", ":")).encode("utf-8")
    ).hexdigest()
    stats = {
        "replayed_events": len(events),
        "phm_events": phm_count,
        "helix_events": helix_count,
        "critical_verdicts": critical_verdicts,
        "stop_holds_asserted": stop_holds,
        "resumes_accepted": resumes,
        "operator_releases": operator_releases,
        "final_state": final_state,
        "final_simulated_hold": final_hold,
    }
    return stats, digest


def verify_deterministic_replay(bundle_dir: Path) -> ReplayVerificationResult:
    """Verify manifest integrity and run two independent deterministic replay passes."""
    validation = validate_bundle_path(bundle_dir)
    if validation.state != "valid_finalized" or validation.errors:
        err_msgs = tuple(
            f"{issue.code}:{issue.path or '-'}:{issue.message}"
            for issue in validation.errors
        )
        return ReplayVerificationResult(
            bundle_dir=bundle_dir,
            integrity_ok=False,
            validation_state=validation.state,
            replayed_events=0,
            phm_events=0,
            helix_events=0,
            critical_verdicts=0,
            stop_holds_asserted=0,
            resumes_accepted=0,
            operator_releases=0,
            final_state=None,
            final_simulated_hold=False,
            replay_digest_sha256="",
            deterministic_match=False,
            errors=err_msgs or (f"unexpected validation state: {validation.state}",),
        )

    reader = BundleReader(bundle_dir)
    events_pass1 = list(reader.iter_events())
    events_pass2 = list(reader.iter_events())
    stats1, digest1 = _replay_pass(events_pass1)
    stats2, digest2 = _replay_pass(events_pass2)
    deterministic = stats1 == stats2 and digest1 == digest2

    return ReplayVerificationResult(
        bundle_dir=bundle_dir,
        integrity_ok=True,
        validation_state=validation.state,
        replayed_events=stats1["replayed_events"],
        phm_events=stats1["phm_events"],
        helix_events=stats1["helix_events"],
        critical_verdicts=stats1["critical_verdicts"],
        stop_holds_asserted=stats1["stop_holds_asserted"],
        resumes_accepted=stats1["resumes_accepted"],
        operator_releases=stats1["operator_releases"],
        final_state=stats1["final_state"],
        final_simulated_hold=stats1["final_simulated_hold"],
        replay_digest_sha256=digest1,
        deterministic_match=deterministic,
        errors=() if deterministic else ("replay digest mismatch between passes",),
    )
