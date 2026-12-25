from tools.inspect import media


def _clock(source, utc, unc):
    return {"source": source, "start_utc": utc, "uncertainty_ms": unc}


def test_media_rejects_v2():
    findings = []
    media.check_version({"v": 2}, "manifest", findings)
    assert findings and findings[0]["code"] == "UNSUPPORTED_VERSION"


def test_media_clock_unknown_requires_nulls():
    assert media.check_clock(_clock("unknown", None, None), "m.clock") == []
    bad = media.check_clock(_clock("unknown", "2026-03-04T11:02:03.250Z", 10), "m.clock")
    assert bad and bad[0]["code"] == "CLOCK_NULLITY"


def test_media_clock_known_requires_utc_and_uncertainty():
    assert media.check_clock(_clock("sntp", "2026-03-04T11:02:03.250Z", 120), "m.clock") == []
    bad = media.check_clock(_clock("phone", None, 120), "m.clock")
    assert bad and bad[0]["code"] == "CLOCK_NULLITY"
    bad2 = media.check_clock(_clock("sntp", "2026-02-30T11:02:03.250Z", 1), "m.clock")
    assert bad2


def test_media_rejects_float_and_bool_integers():
    # CF-L2: fractional floats, underflow/exponent fractions, NaN/Infinity, bool.
    for raw in (b'{"x": 1.5}', b'{"x": 1e-400}', b'{"x": 266667.000000000001}'):
        obj, findings = media.parse_strict(raw, "manifest")
        assert not findings, raw
        assert media.json_int(obj["x"]) is None, raw
    for raw in (b'{"x": NaN}', b'{"x": Infinity}'):
        _obj, findings = media.parse_strict(raw, "manifest")
        assert findings, raw
    assert media.json_int(True) is None
    assert media.json_int(1.0) == 1  # integral notation accepted (Sec. 4.1)
