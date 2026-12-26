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
    second = data.find(b"\xff\xda", data.find(b"\xff\xda") + 1)
    payload = b"\xff\xd9" + b"lure" + b"\xff\xd8"
    seg = b"\xff\xfe" + (len(payload) + 2).to_bytes(2, "big") + payload
    assert validate_jpeg(data[:second] + seg + data[second:], "video.mjpg:0") == []
    # Every between-scan marker code, plus RST0..RST7, before the second SOS.
    inserted = b""
    for marker in (0xC4, 0xCC, 0xDB, 0xDC, 0xDD, 0xFE, *range(0xE0, 0xF0)):
        inserted += b"\xff" + bytes([marker]) + (4).to_bytes(2, "big") + payload[:2]
    for rst in range(0xD0, 0xD8):
        inserted += b"\xff" + bytes([rst])
    # A DA segment is the next SOS itself; covered by the progressive fixture.
    assert validate_jpeg(data[:second] + inserted + data[second:], "video.mjpg:0") == []


def test_jpeg_sof_dimension_mismatch():
    assert validate_jpeg(make_jpeg(), "video.mjpg:0", width=64, height=64)


def test_jpeg_missing_soi_or_eoi():
    assert validate_jpeg(b"\x00\x01" + make_jpeg()[2:], "video.mjpg:0")
    assert validate_jpeg(make_jpeg()[:-2], "video.mjpg:0")


def test_jpeg_ff_fill_before_eoi():
    assert validate_jpeg(make_jpeg()[:-2] + b"\xff\xff\xd9", "video.mjpg:0") == []
    assert validate_jpeg(make_jpeg()[:-2] + b"\xff\xff\xd9\x00", "video.mjpg:0")


def test_jpeg_incremental_chunk_boundaries():
    from tools.inspect.jpeg import JpegValidator
    data = make_progressive_jpeg()
    validator = JpegValidator("video.mjpg:0")
    for byte in data:
        validator.feed(bytes([byte]))
    assert validator.finish() == []
    validator = JpegValidator("video.mjpg:0")
    for i in range(0, len(data), 7):
        validator.feed(data[i:i + 7])
    assert validator.finish() == []


def test_jpeg_header_marker_states_and_sof_min_length():
    from tools.inspect.jpeg import JpegValidator
    # (a) Missing 0xFF prefix before a header marker: removing the FF
    # before the first APP0 segment must fail, even though the segment
    # bytes would otherwise parse cleanly to a valid EOI.
    data = make_jpeg()
    assert data[:3] == b"\xff\xd8\xff"
    assert validate_jpeg(b"\xff\xd8" + data[3:], "video.mjpg:0")
    # A valid JPEG with an extra 0xFF fill byte before APP0 parses, and
    # chunk splits between the fill bytes / marker code and inside the
    # SOF header bytes must not change the verdict.
    filled = b"\xff\xd8\xff\xff" + data[3:]
    assert validate_jpeg(filled, "video.mjpg:0") == []
    validator = JpegValidator("video.mjpg:0")
    for byte in filled:
        validator.feed(bytes([byte]))
    assert validator.finish() == []
    sof = filled.index(b"\xff\xc0")
    for split in (3, 4, sof, sof + 1, sof + 2, sof + 4):
        validator = JpegValidator("video.mjpg:0")
        validator.feed(filled[:split])
        for i in range(split, len(filled), 1):
            validator.feed(filled[i:i + 1])
        assert validator.finish() == [], split
    # (b) SOF length == 7 (only precision/height/width, no component
    # count) is rejected; length 8 is the minimum.
    short_sof = (b"\xff\xd8\xff\xc0\x00\x07\x08\x00\x10\x00\x10"
                 b"\xff\xda\x00\x08\x01\x01\x00\x00\x3f\x00\x11\x22\xff\xd9")
    assert validate_jpeg(short_sof, "video.mjpg:0")
    ok_sof = (b"\xff\xd8\xff\xc0\x00\x08\x08\x00\x10\x00\x10\x01"
              b"\xff\xda\x00\x08\x01\x01\x00\x00\x3f\x00\x11\x22\xff\xd9")
    assert validate_jpeg(ok_sof, "video.mjpg:0") == []
