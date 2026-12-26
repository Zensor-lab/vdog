import json

from fixtures import build_active_clip, build_clip, make_jpeg, write_compact
from tools.inspect.cli import main
from tools.inspect.clip import validate_clip


def _read_index(path):
    return [json.loads(line) for line in path.read_text().splitlines() if line]


def _write_index(path, records):
    path.write_text("".join(json.dumps(r, separators=(",", ":")) + "\n" for r in records))


def _read_manifest(path):
    return json.loads(path.read_text())


def _codes(result):
    return [f["code"] for f in result.findings]


def test_clip_valid_three_frames(tmp_path):
    clip = tmp_path / "clip"
    build_clip(clip, 3)
    result = validate_clip(clip)
    assert result.valid and result.counts == {"frames": 3, "findings": 0}


def test_clip_corrupt_crc_detected(tmp_path):
    clip = tmp_path / "clip"
    build_clip(clip, 2)
    records = _read_index(clip / "frames.jsonl")
    records[0]["crc32"] = "00000000"
    _write_index(clip / "frames.jsonl", records)
    assert "CRC" in _codes(validate_clip(clip))


def test_clip_truncated_index_detected(tmp_path):
    clip = tmp_path / "clip"
    build_clip(clip, 2)
    data = (clip / "frames.jsonl").read_bytes().rstrip(b"\n")
    (clip / "frames.jsonl").write_bytes(data)
    assert validate_clip(clip).findings


def test_clip_truncated_payload_detected(tmp_path):
    clip = tmp_path / "clip"
    build_clip(clip, 2)
    payload = (clip / "video.mjpg").read_bytes()
    (clip / "video.mjpg").write_bytes(payload[:-1])
    assert validate_clip(clip).findings


def test_clip_t_us_off_by_one_detected(tmp_path):
    clip = tmp_path / "clip"
    build_clip(clip, 2)
    records = _read_index(clip / "frames.jsonl")
    records[1]["t_us"] = records[0]["t_us"]
    _write_index(clip / "frames.jsonl", records)
    assert "T_US" in _codes(validate_clip(clip))


def test_clip_offset_off_by_one_detected(tmp_path):
    clip = tmp_path / "clip"
    build_clip(clip, 2)
    records = _read_index(clip / "frames.jsonl")
    records[1]["offset"] += 1
    _write_index(clip / "frames.jsonl", records)
    assert "OFFSET" in _codes(validate_clip(clip))


def test_clip_seq_skip_detected(tmp_path):
    clip = tmp_path / "clip"
    build_clip(clip, 2)
    records = _read_index(clip / "frames.jsonl")
    records[1]["seq"] = 2
    _write_index(clip / "frames.jsonl", records)
    assert "SEQ" in _codes(validate_clip(clip))


def test_clip_huge_index_rejected_before_parse(tmp_path):
    clip = tmp_path / "clip"
    build_clip(clip, 1)
    (clip / "frames.jsonl").write_bytes(b"x" * 1_843_201)
    assert "SIZE" in _codes(validate_clip(clip))


def test_clip_oversized_line_rejected(tmp_path):
    clip = tmp_path / "clip"
    build_clip(clip, 1)
    line = json.dumps({"v": 1, "seq": 1, "offset": 183, "size": 183,
                       "t_us": 66667, "crc32": "00000000", "pad": "x" * 600})
    (clip / "frames.jsonl").write_text(
        (clip / "frames.jsonl").read_text() + json.dumps(line) + "\n")
    assert "INDEX_LINE" in _codes(validate_clip(clip))


def test_clip_manifest_hash_mismatch_detected(tmp_path):
    clip = tmp_path / "clip"
    build_clip(clip, 1)
    manifest = _read_manifest(clip / "manifest.json")
    manifest["files"]["video.mjpg"]["sha256"] = "0" * 64
    write_compact(clip / "manifest.json", manifest)
    assert "HASH" in _codes(validate_clip(clip))


def test_clip_duration_not_above_last_t_us(tmp_path):
    clip = tmp_path / "clip"
    info = build_clip(clip, 2)
    manifest = _read_manifest(clip / "manifest.json")
    manifest["duration_us"] = info["records"][-1]["t_us"]
    write_compact(clip / "manifest.json", manifest)
    assert "DURATION" in _codes(validate_clip(clip))


def test_clip_active_only_reports_active(tmp_path):
    clip = tmp_path / "clip"
    build_active_clip(clip)
    result = validate_clip(clip, allow_active=True)
    assert result.valid and result.state == "active"


def test_clip_ambiguous_part_names_detected(tmp_path):
    clip = tmp_path / "clip"
    build_active_clip(clip)
    (clip / "video.mjpg").write_bytes((clip / "video.mjpg.part").read_bytes())
    assert "AMBIGUOUS" in _codes(validate_clip(clip, allow_active=True))


def test_clip_manifest_and_active_precedence(tmp_path, monkeypatch):
    clip = tmp_path / "clip"
    build_clip(clip, 2)
    active_clip = tmp_path / "active-source"
    build_active_clip(active_clip)
    (clip / "active.json").write_bytes((active_clip / "active.json").read_bytes())
    (clip / "video.mjpg.part").write_bytes((clip / "video.mjpg").read_bytes())
    (clip / "frames.jsonl.part").write_bytes((clip / "frames.jsonl").read_bytes())
    opened = []
    real_open = open
    def spy(file, *args, **kwargs):
        opened.append(str(file))
        return real_open(file, *args, **kwargs)
    monkeypatch.setattr("builtins.open", spy)
    result = validate_clip(clip)
    assert result.valid and result.state == "complete" and result.stale_active
    assert not [p for p in opened if p.endswith(".part")], opened
    assert not any(e["file"].endswith(".part") for e in result.files)


def test_clip_recovered_duration_equality(tmp_path):
    clip = tmp_path / "clip"
    build_clip(clip, 3, recovered=True)
    assert validate_clip(clip).valid
    manifest = _read_manifest(clip / "manifest.json")
    manifest["duration_us"] += 1
    write_compact(clip / "manifest.json", manifest)
    assert "DURATION" in _codes(validate_clip(clip))


def test_clip_recovered_close_reason_mismatch(tmp_path):
    clip = tmp_path / "clip"
    build_clip(clip, 2)
    manifest = _read_manifest(clip / "manifest.json")
    manifest["recovered"] = True  # close_reason stays "duration"
    write_compact(clip / "manifest.json", manifest)
    assert validate_clip(clip).findings


def test_clip_integral_notations_accepted(tmp_path):
    clip = tmp_path / "clip"
    info = build_clip(clip, 2)  # duration 133334
    raw = (clip / "manifest.json").read_text()
    raw = raw.replace('"duration_us":133334', '"duration_us":1.33334e5')
    raw = raw.replace('"frame_count":2', '"frame_count":2.0')
    (clip / "manifest.json").write_text(raw)
    assert validate_clip(clip).valid
    raw = raw.replace('"duration_us":1.33334e5', '"duration_us":133334.5')
    (clip / "manifest.json").write_text(raw)
    assert validate_clip(clip).findings
    assert info["manifest"]["frame_count"] == 2
    # Frame-index `v` accepts integral Decimal spellings (1.0, 1e0) and
    # rejects bool, fractional, huge-exponent and non-1 versions.
    from fixtures import sha256_hex
    def _with_index_v(spelling):
        clip2 = tmp_path / "clip-v"
        build_clip(clip2, 2)
        text = (clip2 / "frames.jsonl").read_text()
        text = text.replace('"v":1', f'"v":{spelling}', 1)
        (clip2 / "frames.jsonl").write_text(text)
        manifest = _read_manifest(clip2 / "manifest.json")
        manifest["files"]["frames.jsonl"] = {
            "bytes": len(text.encode()), "sha256": sha256_hex(text.encode())}
        write_compact(clip2 / "manifest.json", manifest)
        return validate_clip(clip2)
    assert _with_index_v("1.0").valid
    assert _with_index_v("1e0").valid
    assert _with_index_v("1.5").findings
    assert _with_index_v("true").findings
    assert _with_index_v("1e999999").findings
    assert "UNSUPPORTED_VERSION" in _codes(_with_index_v("2.0"))


def test_clip_id_boot_prefix_and_trailing_newline(tmp_path):
    clip = tmp_path / "clip"
    build_clip(clip, 1)
    manifest = _read_manifest(clip / "manifest.json")
    manifest["clip_id"] = "00000000000000000000000000000000-00000000"
    write_compact(clip / "manifest.json", manifest)
    assert "ID" in _codes(validate_clip(clip))
    manifest = _read_manifest(clip / "manifest.json")
    manifest["clip_id"] = info_clip_id(clip) + "\n" if False else "39dba04fcee20cb62d55bb235c3392ec-00000000\n"
    write_compact(clip / "manifest.json", manifest)
    assert "ID" in _codes(validate_clip(clip))


def info_clip_id(clip):
    return _read_manifest(clip / "manifest.json")["clip_id"]


def test_clip_descriptive_dir_name_accepted(tmp_path):
    clip = tmp_path / "my-descriptive-folder"
    build_clip(clip, 1)
    assert validate_clip(clip).valid


def test_clip_require_dir_match(tmp_path):
    clip = tmp_path / "descriptive"
    build_clip(clip, 1)
    assert "ID" in _codes(validate_clip(clip, require_dir_match=True))
    assert validate_clip(clip).valid


def test_clip_empty_index_is_finding(tmp_path):
    clip = tmp_path / "clip"
    build_clip(clip, 1)
    (clip / "frames.jsonl").write_bytes(b"")
    assert validate_clip(clip).findings


def test_clip_cr_in_jsonl_is_finding(tmp_path):
    clip = tmp_path / "clip"
    build_clip(clip, 1)
    (clip / "frames.jsonl").write_bytes((clip / "frames.jsonl").read_bytes().replace(b"\n", b"\r\n"))
    assert validate_clip(clip).findings


def test_clip_label_length_and_jpeg_quality_bounds(tmp_path):
    clip = tmp_path / "clip"
    build_clip(clip, 1)
    manifest = _read_manifest(clip / "manifest.json")
    manifest["firmware_version"] = ""
    write_compact(clip / "manifest.json", manifest)
    assert validate_clip(clip).findings
    manifest = _read_manifest(clip / "manifest.json")
    manifest["firmware_version"] = "0.1.0"
    manifest["profile"]["jpeg_quality"] = 9007199254740992
    write_compact(clip / "manifest.json", manifest)
    assert validate_clip(clip).findings


def test_clip_files_bytes_bounds(tmp_path):
    clip = tmp_path / "clip"
    build_clip(clip, 1)
    manifest = _read_manifest(clip / "manifest.json")
    manifest["files"]["video.mjpg"]["bytes"] = 0
    write_compact(clip / "manifest.json", manifest)
    assert validate_clip(clip).findings


def test_clip_manifest_over_16384_rejected(tmp_path):
    clip = tmp_path / "clip"
    build_clip(clip, 1)
    manifest = _read_manifest(clip / "manifest.json")
    manifest["firmware_version"] = "x" * 17000
    write_compact(clip / "manifest.json", manifest)
    assert "SIZE" in _codes(validate_clip(clip))


def test_clip_frame_count_3601_rejected(tmp_path):
    from fixtures import crc32_hex
    clip = tmp_path / "clip"
    clip.mkdir()
    frame = make_jpeg()
    payload = frame * 3601
    (clip / "video.mjpg").write_bytes(payload)
    lines = []
    for seq in range(3601):
        lines.append(json.dumps({"v": 1, "seq": seq, "offset": seq * len(frame),
                                 "size": len(frame), "t_us": seq,
                                 "crc32": crc32_hex(frame)}, separators=(",", ":")) + "\n")
    (clip / "frames.jsonl").write_text("".join(lines))
    # Manifest only needs to exist for the walk to run; its hash fields will
    # mismatch too, but the 3601st-line COUNT finding must be present.
    manifest = {"v": 1, "device_id": "0123456789abcdef0123456789abcdef",
                "boot_id": "39dba04fcee20cb62d55bb235c3392ec",
                "clip_id": "39dba04fcee20cb62d55bb235c3392ec-00000000",
                "capture_order": 1, "firmware_version": "0.1.0",
                "hardware_revision": "h", "profile": {"width": 16, "height": 16,
                "nominal_fps": 15, "jpeg_quality": 40},
                "clock": {"source": "unknown", "start_utc": None, "uncertainty_ms": None},
                "start_boot_us": 0, "duration_us": 120000000, "frame_count": 3600,
                "dropped_frames": 0, "close_reason": "duration", "recovered": False,
                "files": {"video.mjpg": {"bytes": len(payload), "sha256": "0" * 64},
                          "frames.jsonl": {"bytes": 100, "sha256": "0" * 64}}}
    write_compact(clip / "manifest.json", manifest)
    assert "COUNT" in _codes(validate_clip(clip))


def test_clip_frame_size_zero_and_over_2mib(tmp_path):
    clip = tmp_path / "clip"
    build_clip(clip, 1)
    records = _read_index(clip / "frames.jsonl")
    records[0]["size"] = 0
    _write_index(clip / "frames.jsonl", records)
    assert validate_clip(clip).findings
    records[0]["size"] = 2097153
    _write_index(clip / "frames.jsonl", records)
    assert validate_clip(clip).findings


def test_clip_offset_size_overflow_and_over_payload(tmp_path):
    clip = tmp_path / "clip"
    build_clip(clip, 1)
    records = _read_index(clip / "frames.jsonl")
    records[0]["offset"] = 9007199254740991
    records[0]["size"] = 2
    _write_index(clip / "frames.jsonl", records)
    assert "OFFSET" in _codes(validate_clip(clip))
    records[0]["offset"] = 0
    records[0]["size"] = 9999
    _write_index(clip / "frames.jsonl", records)
    assert "OFFSET" in _codes(validate_clip(clip))


def test_clip_duplicate_keys_and_bom_rejected(tmp_path):
    clip = tmp_path / "clip"
    build_clip(clip, 1)
    raw = (clip / "manifest.json").read_text().replace('{"v":1', '{"v":1,"v":1', 1)
    (clip / "manifest.json").write_text(raw)
    assert validate_clip(clip).findings
    build_clip(clip, 1)
    (clip / "manifest.json").write_bytes(b"\xef\xbb\xbf" + (clip / "manifest.json").read_bytes())
    assert validate_clip(clip).findings


def test_clip_unknown_field_default_exit_1(tmp_path):
    clip = tmp_path / "clip"
    build_clip(clip, 1)
    manifest = _read_manifest(clip / "manifest.json")
    manifest["extra_field"] = "SECRET-VALUE"
    write_compact(clip / "manifest.json", manifest)
    result = validate_clip(clip)
    assert "UNKNOWN_FIELD" in _codes(result) and not result.valid
    assert "SECRET-VALUE" not in json.dumps(result.findings)


def test_clip_active_requires_allow_active(tmp_path):
    clip = tmp_path / "clip"
    build_active_clip(clip)
    assert "ACTIVE_CLIP" in _codes(validate_clip(clip))


def test_clip_both_part_and_plain_is_ambiguous(tmp_path):
    clip = tmp_path / "clip"
    build_active_clip(clip)
    (clip / "frames.jsonl").write_bytes((clip / "frames.jsonl.part").read_bytes())
    assert "AMBIGUOUS" in _codes(validate_clip(clip, allow_active=True))


def test_clip_decimal_huge_exponent_rejected(tmp_path):
    clip = tmp_path / "clip"
    build_clip(clip, 2)
    raw = (clip / "manifest.json").read_text().replace('"duration_us":133334', '"duration_us":1e999999')
    (clip / "manifest.json").write_text(raw)
    assert validate_clip(clip).findings
    # Unknown field with the same compact exponent must not materialize an int.
    raw = (clip / "manifest.json").read_text().replace('"duration_us":1e999999', '"duration_us":133334')
    raw = raw.replace('{"v":1', '{"v":1,"huge_unknown":1e999999', 1)
    (clip / "manifest.json").write_text(raw)
    result = validate_clip(clip)
    assert "UNKNOWN_FIELD" in _codes(result)
    assert isinstance(result.record["huge_unknown"], object) and not isinstance(result.record["huge_unknown"], int)


def test_clip_close_reason_wrong_type_active_fallback(tmp_path):
    clip = tmp_path / "clip"
    build_clip(clip, 1)
    manifest = _read_manifest(clip / "manifest.json")
    manifest["close_reason"] = ["duration"]
    write_compact(clip / "manifest.json", manifest)
    assert validate_clip(clip).findings
    active_src = tmp_path / "active-source"
    build_active_clip(active_src)
    (clip / "active.json").write_bytes((active_src / "active.json").read_bytes())
    result = validate_clip(clip, allow_active=True)
    assert result.state == "active"


def _deeply_nested_document(raw: str) -> str:
    """Insert a 4000-deep unknown-field value, still within 16 KiB."""
    nested = "[" * 4000 + "]" * 4000
    document = raw.replace('{"v":1', '{"v":1,"deep":' + nested, 1)
    assert len(document.encode()) <= 16384
    return document


def _assert_clean_exit_1(capsys, tmp_path):
    captured = capsys.readouterr()
    report = json.loads(captured.out)
    assert report["valid"] is False
    assert report["counts"]["findings"] == len(report["findings"]) >= 1
    assert "Traceback" not in captured.err
    assert str(tmp_path) not in captured.out
    assert str(tmp_path) not in captured.err
    return report


def test_clip_deeply_nested_manifest_json_exit_1(tmp_path, capsys):
    clip = tmp_path / "clip"
    build_clip(clip, 2)
    (clip / "manifest.json").write_text(
        _deeply_nested_document((clip / "manifest.json").read_text()))
    assert main(["validate", str(clip)]) == 1
    report = _assert_clean_exit_1(capsys, tmp_path)
    assert report["counts"]["frames"] >= 0


def test_clip_deeply_nested_active_json_exit_1(tmp_path, capsys):
    clip = tmp_path / "clip"
    build_active_clip(clip)
    (clip / "active.json").write_text(
        _deeply_nested_document((clip / "active.json").read_text()))
    assert main(["validate", str(clip), "--allow-active"]) == 1
    report = _assert_clean_exit_1(capsys, tmp_path)
    assert report["state"] == "active"
