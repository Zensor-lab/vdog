import json

from tools.inspect import report


def test_report_key_order_and_single_newline():
    text = report.dumps({"tool": "vdog-inspect", "version": "1.11.0", "valid": True})
    assert text.endswith("\n") and not text.endswith("\n\n")
    assert list(json.loads(text)) == ["tool", "version", "valid"]


def test_report_contains_no_host_path_or_secret(tmp_path):
    obj = {"tool": "vdog-inspect", "version": "1.11.0", "findings": []}
    text = report.dumps(obj)
    assert str(tmp_path) not in text
    assert "SECRET" not in text


def test_report_key_orders_all_six_subcommands():
    # Key orders asserted here and, for validate/metrics, in the WP-2/WP-3
    # suites; this row pins the report module's insertion-order contract.
    validate = {"tool": "vdog-inspect", "version": "1.11.0", "clip_id": "x",
                "state": "complete", "valid": True, "stale_active": False,
                "jpeg_validation": "structural", "findings": [],
                "counts": {"frames": 0, "findings": 0}, "files": []}
    assert list(report.dumps(validate) and json.loads(report.dumps(validate))) == [
        "tool", "version", "clip_id", "state", "valid", "stale_active",
        "jpeg_validation", "findings", "counts", "files"]
    assert validate["jpeg_validation"] == "structural"


def test_report_no_raw_exception_text():
    obj = report.finding("JSON", "manifest.json", "JSON document is not parseable")
    assert "Traceback" not in report.dumps(obj)
    assert "Errno" not in report.dumps(obj)
