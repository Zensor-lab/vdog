import json

from fixtures import build_clip
from tools.inspect.cli import main


def test_validate_multi_clip_envelope(tmp_path, capsys):
    first, second = tmp_path / "a", tmp_path / "b"
    build_clip(first, 1)
    build_clip(second, 2)
    assert main(["validate", str(first), str(second)]) == 0
    report = json.loads(capsys.readouterr().out)
    assert list(report) == ["tool", "version", "clips", "valid", "counts"]
    assert report["counts"]["clips"] == 2 and report["valid"]
    out = tmp_path / "out"
    assert main(["validate", str(first), "--out-dir", str(out)]) == 0
    assert list(json.loads((out / "validations.json").read_text())) == [
        "tool", "version", "clips", "valid", "counts"]


def test_validate_format_json_only(tmp_path, capsys):
    clip = tmp_path / "clip"
    build_clip(clip, 1)
    assert main(["validate", str(clip), "--format", "json"]) == 0
    try:
        main(["validate", str(clip), "--format", "xml"])
    except SystemExit as error:
        assert error.code == 2
    else:
        raise AssertionError("non-json format must exit 2")
