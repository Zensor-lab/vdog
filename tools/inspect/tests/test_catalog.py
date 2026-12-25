from fixtures import CLIP_ID, clip_line, reserve_line
from tools.inspect.catalog import validate_catalog


def _write(tmp_path, text):
    path = tmp_path / "catalog.jsonl"
    path.write_text(text, encoding="utf-8")
    return path


def _codes(report):
    return [f["code"] for f in report["findings"]]


def test_catalog_valid_reserve_then_clip_same_order(tmp_path):
    report = validate_catalog(_write(tmp_path, reserve_line(42) + clip_line(42)))
    assert report["valid"], report["findings"]
    assert [e["op"] for e in report["entries"]] == ["reserve", "clip"]


def test_catalog_bad_seal_detected(tmp_path):
    # Flip one hex digit of the seal.
    text = reserve_line(1)
    flipped = text[:-4] + ("0" if text[-4] != "0" else "1") + text[-3:]
    report = validate_catalog(_write(tmp_path, flipped + clip_line(1)))
    assert "SEAL" in _codes(report)


def test_catalog_torn_tail_reported(tmp_path):
    report = validate_catalog(_write(tmp_path, reserve_line(1) + clip_line(1)[:-1]))
    assert "TORN_TAIL" in _codes(report)
    assert report["counts"]["entries"] == 1


def test_catalog_cutover_reserve_next_before_clip(tmp_path):
    report = validate_catalog(_write(
        tmp_path, reserve_line(1) + reserve_line(2) + clip_line(1)))
    assert report["valid"], report["findings"]


def test_catalog_line_over_512_rejected(tmp_path):
    long_line = reserve_line(1) + " " * 600 + "\n"
    report = validate_catalog(_write(tmp_path, long_line + clip_line(1)))
    assert "SIZE" in _codes(report)


def test_catalog_cat_parse_bounds_and_recovery_pairing(tmp_path):
    assert validate_catalog(_write(tmp_path, clip_line(1, duration_us=0)))["findings"]
    assert validate_catalog(_write(tmp_path, clip_line(1, frame_count=0)))["findings"]
    assert validate_catalog(_write(tmp_path, clip_line(1, byte_count=0)))["findings"]
    assert validate_catalog(_write(tmp_path, clip_line(1, recovered=True, close_reason="duration")))["findings"]
    assert validate_catalog(_write(tmp_path, clip_line(1, recovered=True, close_reason="recovery")))["valid"]


def test_catalog_start_utc_must_be_real_calendar_instant(tmp_path):
    assert validate_catalog(_write(tmp_path, clip_line(1, start_utc="2026-02-30T11:02:03.250Z")))["findings"]
    assert validate_catalog(_write(tmp_path, clip_line(1, start_utc="2026-03-04T11:02:03.250Z")))["valid"]


def test_catalog_canonical_key_order_and_int_syntax(tmp_path):
    # Leading zero in capture_order: reseal so only canonical syntax fails.
    from fixtures import seal
    line = seal('{"v":1,"op":"reserve","capture_order":042')
    assert validate_catalog(_write(tmp_path, line))["findings"]
    # Reordered keys.
    line = seal('{"op":"reserve","v":1,"capture_order":1')
    assert validate_catalog(_write(tmp_path, line))["findings"]


def test_catalog_bad_op_and_duplicate_clip_id(tmp_path):
    from fixtures import seal
    bad_op = seal('{"v":1,"op":"bogus","capture_order":1')
    assert validate_catalog(_write(tmp_path, bad_op))["findings"]
    # Idempotent duplicate append (same clip_id + order) is not a new clip.
    dup = validate_catalog(_write(tmp_path, clip_line(42) + clip_line(42)))
    assert dup["valid"], dup["findings"]
    # Distinct clip_ids sharing capture_order collide.
    other = "39dba04fcee20cb62d55bb235c3392ec-00000001"
    assert "ORDER" in _codes(validate_catalog(_write(tmp_path, clip_line(42) + clip_line(42, clip_id=other))))


def test_catalog_trailing_watermark_reserve_valid(tmp_path):
    report = validate_catalog(_write(
        tmp_path, reserve_line(1) + clip_line(1) + reserve_line(99)))
    assert report["valid"], report["findings"]


def test_catalog_start_utc_escaped_spelling_rejected(tmp_path):
    import json
    from fixtures import seal
    # Decoded value is exactly the valid 24-char instant
    # "2026-01-02T03:04:05.000Z", so a naive json.loads check would
    # accept it; only the raw-ASCII check rejects the escape.
    assert json.loads('"\\u0032026-01-02T03:04:05.000Z"') == "2026-01-02T03:04:05.000Z"
    body = ('{"v":1,"op":"clip","clip_id":"' + CLIP_ID + '","capture_order":1,'
            '"start_boot_us":1000000,"start_utc":"\\u0032026-01-02T03:04:05.000Z",'
            '"duration_us":266667,"frame_count":3,"bytes":1000,"close_reason":"duration","recovered":false')
    report = validate_catalog(_write(tmp_path, seal(body)))
    assert report["findings"]
    assert any(f["location"].endswith("start_utc") for f in report["findings"])


def test_catalog_duplicate_conflicting_and_order_collision(tmp_path):
    assert validate_catalog(_write(tmp_path, clip_line(42) + clip_line(42)))["valid"]
    assert validate_catalog(_write(tmp_path, clip_line(42) + clip_line(42, duration_us=999999)))["findings"]
    other = "39dba04fcee20cb62d55bb235c3392ec-00000001"
    report = validate_catalog(_write(tmp_path, clip_line(42) + clip_line(43, clip_id=other) + clip_line(43)))
    assert "ORDER" in _codes(report)


def test_catalog_out_dir_inside_parent_rejected(tmp_path):
    from tools.inspect.cli import main
    catalog_dir = tmp_path / "input"; catalog_dir.mkdir()
    catalog = catalog_dir / "catalog.jsonl"
    catalog.write_text(reserve_line(1) + clip_line(1))
    assert main(["catalog", str(catalog), "--out-dir", str(catalog_dir)]) == 2
    assert main(["catalog", str(catalog), "--out-dir", str(catalog_dir / "sub")]) == 2
    blob = tmp_path / "blob.bin"; blob.write_bytes(b"hello")
    assert main(["hash", str(blob), "--out-dir", str(tmp_path / "hash-out")]) == 0
