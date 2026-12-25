"""Full structural JPEG walk: SOI -> SOF -> SOS -> entropy -> EOI (Sec. 4.5)."""

from __future__ import annotations

from .report import finding

SOF_MARKERS = frozenset(m for m in range(0xC0, 0xD0) if m not in {0xC4, 0xC8, 0xCC})
IN_SCAN_CODES = frozenset(
    {0x00, 0xC4, 0xCC, 0xDA, 0xDB, 0xDC, 0xDD, 0xFE, 0xD8, 0xD9}
    | set(range(0xD0, 0xD8)) | set(range(0xE0, 0xF0))
)


def sof_dimensions(data: bytes):
    """Return (width, height) from first SOF, or None. Raises ValueError."""
    if len(data) < 2 or data[:2] != b"\xff\xd8":
        raise ValueError("not SOI")
    pos, end = 2, len(data)
    while pos < end:
        if data[pos] != 0xFF:
            raise ValueError("expected marker prefix")
        while pos < end and data[pos] == 0xFF:
            pos += 1
        if pos >= end:
            raise ValueError("truncated marker")
        marker = data[pos]
        pos += 1
        if marker in (0x00, 0x01, 0xD8) or 0xD0 <= marker <= 0xD7:
            continue
        if marker == 0xD9:
            return None
        if pos + 2 > end:
            raise ValueError("truncated length")
        length = int.from_bytes(data[pos:pos + 2], "big")
        if length < 2 or pos + length > end:
            raise ValueError("bad segment length")
        if marker in SOF_MARKERS:
            if length < 8:
                raise ValueError("SOF too short")
            height = int.from_bytes(data[pos + 3:pos + 5], "big")
            width = int.from_bytes(data[pos + 5:pos + 7], "big")
            return width, height
        pos += length
    return None


def validate_jpeg(data: bytes, location: str, *, width=None, height=None) -> list:
    """Return structural findings for one frame slice."""
    findings: list = []
    if len(data) < 4 or data[:2] != b"\xff\xd8":
        return [finding("JPEG", location, "frame does not start with SOI")]
    pos, end = 2, len(data)
    scanning = False
    seen_sof = False
    dims = None
    while pos < end:
        if scanning and data[pos] != 0xFF:
            pos += 1
            continue
        if data[pos] != 0xFF:
            findings.append(finding("JPEG", location, "expected marker prefix"))
            return findings
        marker_start = pos
        while pos < end and data[pos] == 0xFF:
            pos += 1
        if pos >= end:
            findings.append(finding("JPEG", location, "truncated marker sequence"))
            return findings
        marker = data[pos]
        if scanning and marker not in IN_SCAN_CODES:
            pos += 1  # entropy byte that merely looks like a marker
            continue
        if scanning and marker in (0x00,) or (scanning and 0xD0 <= marker <= 0xD7):
            pos += 1
            continue
        if scanning and marker == 0xD9:
            if marker_start + 2 != end:
                findings.append(finding("JPEG", location, "trailing bytes after EOI"))
            if not seen_sof:
                findings.append(finding("JPEG", location, "missing SOF before EOI"))
            if dims is not None and width is not None and height is not None and dims != (width, height):
                findings.append(finding("JPEG", location, "SOF dimensions do not match profile"))
            return findings
        if scanning and marker == 0xD8:
            findings.append(finding("JPEG", location, "second SOI inside scan data"))
            return findings
        pos += 1
        if marker in (0x00, 0x01, 0xD8) or 0xD0 <= marker <= 0xD7:
            continue
        if marker == 0xD9:  # EOI before any scan
            findings.append(finding("JPEG", location, "missing SOS before EOI"))
            return findings
        if pos + 2 > end:
            findings.append(finding("JPEG", location, "truncated segment length"))
            return findings
        length = int.from_bytes(data[pos:pos + 2], "big")
        if length < 2 or pos + length > end:
            findings.append(finding("JPEG", location, "segment length out of bounds"))
            return findings
        if marker in SOF_MARKERS:
            if length < 8:
                findings.append(finding("JPEG", location, "SOF segment too short"))
                return findings
            dims = (int.from_bytes(data[pos + 5:pos + 7], "big"),
                    int.from_bytes(data[pos + 3:pos + 5], "big"))
            seen_sof = True
        if marker == 0xDA:
            if not seen_sof:
                findings.append(finding("JPEG", location, "SOS before SOF"))
                return findings
            scanning = True
        pos += length
    findings.append(finding("JPEG", location, "missing EOI"))
    return findings
