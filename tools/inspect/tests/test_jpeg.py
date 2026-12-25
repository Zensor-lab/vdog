from fixtures import make_jpeg, make_progressive_jpeg
from tools.inspect.jpeg import sof_dimensions, validate_jpeg


def test_jpeg_sof_dimensions():
    assert sof_dimensions(make_jpeg()) == (16, 16)


def test_jpeg_truncated_segment_is_finding():
    data = make_jpeg()
    # Truncate inside the first segment: length field says more than remains.
    assert validate_jpeg(data[:10], "video.mjpg:0")


def test_jpeg_missing_sos_is_finding():
    # SOI + a length segment, then EOI: no SOS ever opened.
    data = b"\xff\xd8\xff\xe0\x00\x04\x00\x00\xff\xd9"
    assert validate_jpeg(data, "video.mjpg:0")


def test_jpeg_missing_sof_is_finding():
    data = b"\xff\xd8\xff\xda\x00\x08\x01\x01\x00\x00\x3f\x00\x11\x22\xff\xd9"
    assert validate_jpeg(data, "video.mjpg:0")


def test_jpeg_double_jpeg_record_rejected():
    frame = make_jpeg()
    assert validate_jpeg(frame + frame, "video.mjpg:0")


def test_jpeg_trailing_bytes_after_eoi_rejected():
    assert validate_jpeg(make_jpeg() + b"\x00\x01", "video.mjpg:0")


def test_jpeg_progressive_between_scan_segments():
    data = make_progressive_jpeg()
    assert validate_jpeg(data, "video.mjpg:0") == []
    # Insert a COM segment (payload contains FF D9 / FF D8 lures) before the
    # second SOS; a length-aware walk must skip it, not stop on the lures.
    second = data.find(b"\xff\xda", data.find(b"\xff\xda") + 1)
    payload = b"\xff\xd9" + b"lure" + b"\xff\xd8"
    seg = b"\xff\xfe" + (len(payload) + 2).to_bytes(2, "big") + payload
    assert validate_jpeg(data[:second] + seg + data[second:], "video.mjpg:0") == []


def test_jpeg_sof_dimension_mismatch():
    assert validate_jpeg(make_jpeg(), "video.mjpg:0", width=64, height=64)


def test_jpeg_missing_soi_or_eoi():
    assert validate_jpeg(b"\x00\x01" + make_jpeg()[2:], "video.mjpg:0")
    assert validate_jpeg(make_jpeg()[:-2], "video.mjpg:0")
