"""Old evidence is reported as stale; tampered evidence is refused."""

from __future__ import annotations

import importlib.util
import json
import subprocess
from pathlib import Path

import pytest

# Loaded by path: a sourced ROS environment has its own "scripts" package.
_SPEC = importlib.util.spec_from_file_location(
    "validate_telemetry_public_summary",
    Path(__file__).resolve().parents[2] / "scripts" / "validate_telemetry_public_summary.py",
)
validator = importlib.util.module_from_spec(_SPEC)
_SPEC.loader.exec_module(validator)


def _git(repo, *args):
    return subprocess.run(
        ["git", "-c", "user.name=t", "-c", "user.email=t@example.com",
         "-c", "core.hooksPath=/dev/null", *args],
        cwd=repo, check=True, text=True, stdout=subprocess.PIPE,
    ).stdout.strip()


@pytest.fixture
def repo(tmp_path, monkeypatch):
    root = tmp_path / "repo"
    (root / "blackboxrs").mkdir(parents=True)
    (root / "blackboxrs" / "guard.py").write_text("A = 1\n")
    _git(root, "init", "-q")
    _git(root, "add", ".")
    _git(root, "commit", "-q", "-m", "validated")
    summary = json.loads(validator.DEFAULT_SUMMARY.read_text())
    summary["provenance"]["validated_source_commit"] = _git(root, "rev-parse", "HEAD")
    summary["provenance"]["validated_source_tree"] = _git(root, "rev-parse", "HEAD^{tree}")
    monkeypatch.setattr(validator, "REPO_ROOT", root)
    return root, summary, tmp_path / "summary.json"


def _validate(summary, path):
    path.write_text(json.dumps(summary))
    return validator.validate(path)


def test_unchanged_source_is_current(repo):
    root, summary, path = repo
    (root / "README.md").write_text("docs only\n")
    _git(root, "add", ".")
    _git(root, "commit", "-q", "-m", "docs")
    assert _validate(summary, path)["evidence_status"] == "current"


def test_changed_source_is_stale_and_listed_but_not_a_failure(repo, monkeypatch, capsys):
    root, summary, path = repo
    (root / "blackboxrs" / "guard.py").write_text("A = 2\n")
    _git(root, "commit", "-q", "-am", "edit guard")
    report = _validate(summary, path)
    assert report["evidence_status"] == "stale"
    assert report["source_changed_since_validation"] == ["blackboxrs/guard.py"]
    step_summary = path.with_name("step.md")
    monkeypatch.setenv("GITHUB_ACTIONS", "true")
    monkeypatch.setenv("GITHUB_STEP_SUMMARY", str(step_summary))
    monkeypatch.setattr("sys.argv", ["validate", str(path)])
    assert validator.main() == 0
    assert "::warning" in capsys.readouterr().out
    assert "STALE" in step_summary.read_text()


@pytest.mark.parametrize("tamper", [
    lambda s: s["bag"]["manifest"]["payloads"][0].update(sha256="0" * 64),
    lambda s: s["bag"].update(size_bytes=1),
    lambda s: s["bag"].update(metadata_sha256="0" * 64),
    lambda s: s["provenance"].update(validated_source_tree="0" * 40),
    lambda s: s["provenance"].update(validated_worktree_clean=False),
])
def test_tampered_evidence_fails_even_when_stale(repo, tamper):
    root, summary, path = repo
    (root / "blackboxrs" / "guard.py").write_text("A = 2\n")
    _git(root, "commit", "-q", "-am", "edit guard")
    tamper(summary)
    with pytest.raises(ValueError):
        _validate(summary, path)


def test_commit_outside_history_fails(repo):
    root, summary, path = repo
    _git(root, "checkout", "-q", "--orphan", "other")
    _git(root, "commit", "-q", "-m", "unrelated")
    with pytest.raises(ValueError, match="not in HEAD history"):
        _validate(summary, path)
