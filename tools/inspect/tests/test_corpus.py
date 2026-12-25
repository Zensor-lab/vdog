import json
from pathlib import Path

import pytest

from tools.inspect.clip import validate_clip

ROOT = Path(__file__).resolve().parents[3]
FIXTURES = ROOT / "contracts" / "fixtures" / "media"


def _index():
    entries = json.loads((ROOT / "contracts" / "fixtures" / "fixtures.json").read_bytes())["fixtures"]
    return [e for e in entries if e.get("kind") in ("clip", "active")]


PRECEDENCE = {"active-manifest-precedence", "active-manifest-precedence-divergent"}
OTHER_ACTIVE_VALID = {
    "active-index-final-payload-part", "active-payload-final-index-part",
    "active-torn-manifest-recovers", "active-unknown-clock", "active-with-manifest",
}
CHECKSUM_ONLY_INVALID = {
    "checksum-hash-mismatch", "checksum-size-mismatch",
    "checksums-missing-entry", "checksums-sha-trailing-newline",
    "checksums-size-non-integer",
}


def _name(entry):
    return entry["id"].rsplit("/", 1)[-1]


@pytest.mark.parametrize("entry", [e for e in _index() if e["expected"] == "valid"],
                         ids=lambda e: _name(e))
def test_corpus_valid_fixtures_all_pass(entry):
    path = FIXTURES / "valid" / _name(entry)
    assert path.is_dir()
    if _name(entry) in OTHER_ACTIVE_VALID:
        assert validate_clip(path, allow_active=True).valid
        assert "ACTIVE_CLIP" in [f["code"] for f in validate_clip(path).findings]
    else:
        # 17 kind==clip + 2 precedence fixtures pass without --allow-active.
        assert validate_clip(path).valid


@pytest.mark.parametrize("entry", [e for e in _index()
                                   if e["expected"] == "invalid" and _name(e) not in CHECKSUM_ONLY_INVALID],
                         ids=lambda e: _name(e))
def test_corpus_invalid_fixtures_all_fail(entry):
    path = FIXTURES / "invalid" / _name(entry)
    assert path.is_dir()
    if entry["kind"] == "active":
        result = validate_clip(path, allow_active=True)
        assert not result.valid
        # Must fail on a real defect, not merely ACTIVE_CLIP.
        assert any(f["code"] != "ACTIVE_CLIP" for f in result.findings)
    else:
        assert not validate_clip(path).valid
