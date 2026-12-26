"""Incremental structural JPEG walk: SOI -> SOF -> SOS -> entropy -> EOI."""
from __future__ import annotations
from .report import finding
SOF_MARKERS = frozenset(m for m in range(0xC0, 0xD0) if m not in {0xC4, 0xC8, 0xCC})
IN_SCAN_CODES = frozenset({0x00, 0xC4, 0xCC, 0xDA, 0xDB, 0xDC, 0xDD, 0xFE, 0xD8, 0xD9} | set(range(0xD0, 0xD8)) | set(range(0xE0, 0xF0)))

class JpegValidator:
    """Byte-state machine; feed() chunks, finish() returns findings.

    Header markers use two explicit states: EXPECT_FF requires the
    first 0xFF byte (any other byte is a finding), then MARKER_CODE
    consumes repeated 0xFF fill bytes before dispatching the marker.
    """
    def __init__(self, location, *, width=None, height=None):
        self.location = location; self.width = width; self.height = height
        self.state = "SOI_FF"; self.total = 0; self.findings = []
        self.scanning = False; self.seen_sof = False; self.dims = None
        self.eoi_end = None; self._len_buf = bytearray(); self._seg_left = 0
        self._sof_buf = bytearray(); self._is_sof = False; self._after_seg = "header"
        self._dead = False
    def _fail(self, msg):
        if not self.findings: self.findings.append(finding("JPEG", self.location, msg))
        self._dead = True
    def feed(self, chunk):
        for b in chunk:
            if self._dead: return
            self.total += 1
            if self.eoi_end is not None:
                self._fail("trailing bytes after EOI"); return
            self._step(b)
    def _step(self, b):
        s = self.state
        if s == "SOI_FF":
            if b != 0xFF: self._fail("frame does not start with SOI")
            else: self.state = "SOI_D8"
        elif s == "SOI_D8":
            if b != 0xD8: self._fail("frame does not start with SOI")
            else: self.state = "EXPECT_FF"
        elif s == "EXPECT_FF":
            if b != 0xFF: self._fail("missing 0xFF before header marker")
            else: self.state = "MARKER_CODE"
        elif s == "MARKER_CODE":
            if b == 0xFF: return
            self._header_marker(b)
        elif s == "scan_ff":
            if b == 0xFF: return
            self._scan_marker(b)
        elif s == "scan":
            if b == 0xFF: self.state = "scan_ff"
        elif s == "length":
            self._len_buf.append(b)
            if len(self._len_buf) == 2:
                length = int.from_bytes(self._len_buf, "big"); self._len_buf.clear()
                if length < 2: self._fail("segment length out of bounds")
                elif getattr(self, "_sof_marker", False) and length < 8:
                    self._fail("SOF segment length out of bounds")
                else:
                    self._seg_left = length - 2; self._is_sof = self._sof_marker
                    self._sof_buf.clear()
                    self.state = "segment" if self._seg_left else self._after_length()
        elif s == "segment":
            if self._is_sof and len(self._sof_buf) < 5: self._sof_buf.append(b)
            self._seg_left -= 1
            if self._seg_left == 0: self.state = self._after_length()
    def _after_length(self):
        if self._is_sof:
            if len(self._sof_buf) < 5: self._fail("SOF segment too short"); return "dead"
            self.dims = (int.from_bytes(self._sof_buf[3:5], "big"), int.from_bytes(self._sof_buf[1:3], "big"))
            self.seen_sof = True
        return "scan" if self._after_seg == "scan" else "EXPECT_FF"
    def _header_marker(self, m):
        if m in (0x00, 0x01, 0xD8) or 0xD0 <= m <= 0xD7: self.state = "EXPECT_FF"
        elif m == 0xD9: self._fail("missing SOS before EOI")
        else: self._start_segment(m, "header")
    def _scan_marker(self, m):
        if m == 0x00 or 0xD0 <= m <= 0xD7: self.state = "scan"
        elif m == 0xD9:
            self.eoi_end = self.total
            if not self.seen_sof: self._fail("missing SOF before EOI")
            elif self.width is not None and self.height is not None and self.dims != (self.width, self.height):
                self._fail("SOF dimensions do not match profile")
        elif m == 0xD8: self._fail("second SOI inside scan data")
        elif m in IN_SCAN_CODES: self._start_segment(m, "scan")
        else: self.state = "scan"
    def _start_segment(self, m, after):
        if m == 0xDA and not self.seen_sof: self._fail("SOS before SOF"); return
        self._sof_marker = m in SOF_MARKERS; self._after_seg = "scan" if m == 0xDA else after
        if m == 0xDA: self.scanning = True
        self.state = "length"
    def finish(self):
        if self._dead: return self.findings
        if self.eoi_end is not None:
            if self.width is not None and self.height is not None and self.dims != (self.width, self.height):
                return [finding("JPEG", self.location, "SOF dimensions do not match profile")]
            return []
        if self.total < 2 or self.state in ("SOI_FF", "SOI_D8"):
            return [finding("JPEG", self.location, "frame does not start with SOI")]
        if self.state == "length" and len(self._len_buf) < 2:
            return [finding("JPEG", self.location, "truncated segment length")]
        return [finding("JPEG", self.location, "missing EOI")]

def validate_jpeg(data, location, *, width=None, height=None):
    v = JpegValidator(location, width=width, height=height); v.feed(data); return v.finish()

def sof_dimensions(data):
    v = JpegValidator("sof")
    for i in range(0, len(data), 65536): v.feed(data[i:i+65536])
    if v.dims is None: raise ValueError("no SOF")
    return v.dims
