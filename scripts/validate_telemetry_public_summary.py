#!/usr/bin/env python3
"""Validate the scrubbed telemetry summary and its source-code binding."""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import subprocess
import sys
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[1]
if str(REPO_ROOT) not in sys.path:
    sys.path.insert(0, str(REPO_ROOT))

from blackboxrs.prevention.bag_manifest import (  # noqa: E402
    BAG_MANIFEST_SCHEMA,
    BagManifest,
    compute_manifest_sha256,
)


DEFAULT_SUMMARY = (
    REPO_ROOT / "examples/telemetry_health/genuine_go2_evidence_summary.json"
)
# Digest of the committed summary. The bag is private, so nothing here can prove
# the numbers; the pin makes any edit to them fail until this line is edited too.
# Someone who changes both passes. The git history of the two is the real record.
_PINNED_SHA256 = "f3b24d052eff1df62ee74ab9e3ea22b9afefea17053c1fd54feec8c124e81865"
_SHA256 = re.compile(r"^[0-9a-f]{64}$")
_COMMIT = re.compile(r"^[0-9a-f]{40}$")
_GIT_OBJECT = re.compile(r"^[0-9a-f]{40}(?:[0-9a-f]{24})?$")
# Everything the recorded result depends on. A change here does not make the
# evidence false, it makes it old: the status becomes "stale" until someone with
# the private bag repeats the run. Only tampering or broken provenance fails.
_EVIDENCE_SOURCES = (
    "blackboxrs",
    "tests",
    "scripts/characterize_go2_pose_telemetry.py",
    "scripts/run_telemetry_health_experiment.py",
    "scripts/telemetry_health_publisher.py",
    "scripts/validate_telemetry_thresholds.py",
    "examples/demo_runtime_telemetry_health.py",
)


def validate(summary_path: Path) -> dict:
    raw = Path(summary_path).read_bytes()
    if hashlib.sha256(raw).hexdigest() != _PINNED_SHA256:
        raise ValueError("public summary does not match the pinned digest")
    summary = json.loads(raw)
    bag = summary["bag"]
    provenance = summary["provenance"]
    if bag["digest_schema"] != BAG_MANIFEST_SCHEMA:
        raise ValueError("public summary does not use bag-manifest-v2")
    manifest = BagManifest.model_validate(bag["manifest"])
    manifest_hash = compute_manifest_sha256(manifest)
    if bag["canonical_manifest_sha256"] != manifest_hash:
        raise ValueError("public summary canonical manifest hash is inconsistent")
    if bag["metadata_sha256"] != manifest.metadata.sha256:
        raise ValueError("public summary metadata hash is inconsistent")
    if bag["size_bytes"] != manifest.total_size:
        raise ValueError("public summary bag size is inconsistent")
    if not manifest.payloads:
        raise ValueError("public summary omits payload file hashes")
    if not all(_SHA256.fullmatch(record.sha256) for record in manifest.payloads):
        raise ValueError("public summary contains an invalid payload hash")

    validated_commit = provenance["validated_source_commit"]
    validated_tree = provenance["validated_source_tree"]
    if not _COMMIT.fullmatch(validated_commit):
        raise ValueError("public summary source commit is invalid")
    if not _GIT_OBJECT.fullmatch(validated_tree):
        raise ValueError("public summary source tree is invalid")
    actual_tree = _git("rev-parse", f"{validated_commit}^{{tree}}")
    if actual_tree != validated_tree:
        raise ValueError("public summary source tree does not match its commit")
    ancestor = subprocess.run(
        ["git", "merge-base", "--is-ancestor", validated_commit, "HEAD"],
        cwd=REPO_ROOT,
        check=False,
    )
    if ancestor.returncode != 0:
        raise ValueError("public summary source commit is not in HEAD history")
    changed = _git(
        "diff", "--name-only", validated_commit, "HEAD", "--", *_EVIDENCE_SOURCES
    ).splitlines()
    if provenance.get("validated_worktree_clean") is not True:
        raise ValueError("public summary does not record a clean validation tree")

    serialized = json.dumps(summary, sort_keys=True)
    if "/home/" in serialized or "extended_5min/" in serialized:
        raise ValueError("public summary leaks a private absolute path")
    return {
        "validated_source_commit": validated_commit,
        "validated_source_tree": validated_tree,
        "canonical_manifest_sha256": manifest_hash,
        "payload_count": len(manifest.payloads),
        "evidence_status": "stale" if changed else "current",
        "source_changed_since_validation": changed,
    }


def _git(*arguments: str) -> str:
    return subprocess.run(
        ["git", *arguments],
        cwd=REPO_ROOT,
        text=True,
        stdout=subprocess.PIPE,
        check=True,
    ).stdout.strip()


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("summary", type=Path, nargs="?", default=DEFAULT_SUMMARY)
    args = parser.parse_args()
    report = validate(args.summary)
    print(json.dumps(report, indent=2, sort_keys=True))
    changed = report["source_changed_since_validation"]
    commit = report["validated_source_commit"][:7]
    if changed:
        line = (
            f"Telemetry evidence is STALE: it is internally consistent, matches the pinned "
            f"digest and names commit {commit}, but {len(changed)} source or test files changed since. Repeating it needs the "
            "private GO2 bag."
        )
    else:
        line = f"Telemetry evidence is CURRENT: no source or test changed since {commit}."
    print(line)
    if os.environ.get("GITHUB_ACTIONS") == "true" and changed:
        print(f"::warning title=Telemetry evidence stale::{line}")
    step_summary = os.environ.get("GITHUB_STEP_SUMMARY")
    if step_summary:
        with open(step_summary, "a", encoding="utf-8") as handle:
            handle.write(line + "\n")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
