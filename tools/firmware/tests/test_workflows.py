"""Structural invariants for the two firmware workflows (master plan 0.9.14).

The authoritative check for a workflow is its real hosted run, which this
checkout cannot perform. This module is the strongest local evidence available:
a real YAML parse plus assertions for every rule the plan requires (CI-T01,
CI-T02, CI-T04, CI-T05, CI-T12, CI-T13) so a later edit cannot silently break
one. ``actionlint`` is not installed on this host; when it becomes available it
complements, and does not replace, these assertions.
"""

from __future__ import annotations

import os
import re
import subprocess
from pathlib import Path
from typing import Any

import pytest
import yaml

REPO_ROOT = Path(__file__).resolve().parents[3]
WORKFLOWS = {
    "firmware-pr": REPO_ROOT / ".github/workflows/firmware-pr.yml",
    "firmware-main": REPO_ROOT / ".github/workflows/firmware-main.yml",
}

# Resolved with the GitHub API on 2026-11-21; each commit's own tag ref matches.
PINNED_ACTIONS = {
    "actions/checkout@08c6903cd8c0fde910a37f88322edcfb5dd907a8": "v5.0.0",
    "actions/upload-artifact@ea165f8d65b6e75b540449e92b4886f43607fa02": "v4.6.2",
    "actions/download-artifact@d3f86a106a0bac45b974a628896c90dbdf5c8093": "v4.3.0",
    "astral-sh/setup-uv@37802adc94f370d6bfd71619e3f0bf239e1f3b78": "v7.6.0",
    "actions/cache@0057852bfaa89a56745cba8c7296529d2fc39830": "v4.3.0",
}
FULL_SHA = re.compile(r"^[0-9a-f]{40}$")
STABLE_CHECKS = ("firmware-build", "firmware-host-tests", "firmware-package-tests")
STAGE_1_13_CHECKS = ("firmware-embedded-build-only", "inspect-tests")
_RAW: dict[str, str] = {}


def load(name: str) -> dict[str, Any]:
    path = WORKFLOWS[name]
    assert path.is_file(), f"{path} must exist"
    with path.open(encoding="utf-8") as handle:
        return yaml.safe_load(handle)


# PyYAML implements YAML 1.1, where the bare `on:` key parses as True.
def triggers(workflow: dict[str, Any]) -> dict[str, Any]:
    return workflow.get("on") or workflow.get(True)


def steps(job: dict[str, Any]) -> list[dict[str, Any]]:
    return list(job.get("steps") or [])


def uses(job: dict[str, Any]) -> list[str]:
    return [s["uses"] for s in steps(job) if "uses" in s]


# ---------------------------------------------------------------------------
# Parsing and shared shape
# ---------------------------------------------------------------------------


@pytest.mark.parametrize("name", sorted(WORKFLOWS))
def test_workflow_is_valid_yaml_with_the_expected_shape(name: str) -> None:
    workflow = load(name)
    assert workflow["name"] == name
    assert isinstance(workflow["jobs"], dict) and workflow["jobs"]
    # Top-level least privilege: read-only contents everywhere by default.
    assert workflow["permissions"] == {"contents": "read"}
    assert set(workflow["jobs"]) >= set(STABLE_CHECKS)


@pytest.mark.parametrize("name", sorted(WORKFLOWS))
def test_no_path_filters_and_no_forbidden_events(name: str) -> None:
    """CI-T01: documentation changes run the same build; no privileged events."""
    on = triggers(load(name))
    assert set(on) <= {"pull_request", "push"}, f"{name} has an unexpected trigger {set(on)}"
    for key in ("pull_request", "push"):
        if key in on:
            assert "paths" not in (on[key] or {}), f"{name}:{key} must not filter paths"
    for forbidden in ("pull_request_target", "workflow_run", "workflow_dispatch"):
        assert forbidden not in on, f"{name} must not trigger on {forbidden}"


@pytest.mark.parametrize("name", sorted(WORKFLOWS))
def test_every_third_party_action_is_pinned_to_a_resolved_sha(name: str) -> None:
    """CI-T12: full commit SHA, and the comment records the resolved commit."""
    workflow = load(name)
    text = _RAW[name]
    for job_name, job in workflow["jobs"].items():
        for step in steps(job):
            ref = step.get("uses")
            if not ref:
                continue
            if not ref.startswith(("actions/", "astral-sh/")):
                pytest.fail(f"{name}:{job_name} uses a local/unreviewed action {ref!r}")
            assert "@" in ref and FULL_SHA.match(ref.split("@", 1)[1]), (
                f"{name}:{job_name} {ref!r} is not pinned to a full commit SHA"
            )
            assert ref in PINNED_ACTIONS, f"unreviewed action pin {ref!r}"
            assert ref.split("@", 1)[1] in text and PINNED_ACTIONS[ref] in text, (
                f"{name}:{job_name} must record the resolved commit for {ref}"
            )


@pytest.fixture(autouse=True, scope="module")
def _load_raw() -> None:
    for name, path in WORKFLOWS.items():
        _RAW[name] = path.read_text(encoding="utf-8")


@pytest.mark.parametrize("name", sorted(WORKFLOWS))
def test_checkouts_never_persist_credentials(name: str) -> None:
    for job_name, job in load(name)["jobs"].items():
        for step in steps(job):
            if str(step.get("uses", "")).startswith("actions/checkout@"):
                assert step.get("with", {}).get("persist-credentials") is False, (
                    f"{name}:{job_name} checkout must not persist credentials"
                )


@pytest.mark.parametrize("name", sorted(WORKFLOWS))
def test_stable_check_names_contain_no_variable(name: str) -> None:
    """CI-T04: required-check names are constant across commits and runs."""
    for check in STABLE_CHECKS:
        job = load(name)["jobs"][check]
        assert job["name"] == check
        assert "${{" not in str(job["name"])
        assert "${{" not in check


# ---------------------------------------------------------------------------
# firmware-pr specifics
# ---------------------------------------------------------------------------


def test_pr_builds_the_immutable_head_sha_not_the_merge_ref() -> None:
    """CI-T02."""
    workflow = load("firmware-pr")
    assert triggers(workflow)["pull_request"]["types"] == [
        "opened",
        "reopened",
        "synchronize",
        "ready_for_review",
    ]
    for check in STABLE_CHECKS + STAGE_1_13_CHECKS:
        job = workflow["jobs"][check]
        checkout = steps(job)[0]
        assert checkout["with"]["ref"] == "${{ github.event.pull_request.head.sha }}"
        assert checkout["with"]["persist-credentials"] is False
    build_steps = steps(workflow["jobs"]["firmware-build"])
    identity = next(s for s in build_steps if s.get("id") == "identity")
    # The built source is the immutable head SHA, and the job fails unless the
    # checkout really is that commit; the merge SHA is never built.
    assert identity["env"]["HEAD_SHA"] == "${{ github.event.pull_request.head.sha }}"
    assert identity["env"]["PR_NUMBER"] == "${{ github.event.pull_request.number }}"
    build = "\n".join(str(s.get("run", "")) for s in build_steps)
    assert 'checked_out="$(git rev-parse HEAD)"' in build
    assert '"$HEAD_SHA"' in build
    assert "GITHUB_SHA" in build  # recorded as explicitly not built
    package = next(s for s in build_steps if "tools.firmware.package" in str(s.get("run", "")))
    assert package["env"]["BASE_SHA"] == "${{ github.event.pull_request.base.sha }}"


def test_pr_cancels_superseded_runs_per_pr_number() -> None:
    """CI-T13."""
    concurrency = load("firmware-pr")["concurrency"]
    assert concurrency["cancel-in-progress"] is True
    assert concurrency["group"] == "firmware-pr-${{ github.event.pull_request.number }}"


def test_pr_artifact_is_head_hash_named_and_retained_14_days() -> None:
    job = load("firmware-pr")["jobs"]["firmware-build"]
    body = "\n".join(str(s.get("run", "")) for s in steps(job))
    assert "vdog-xiao-sense-pr-${PR_NUMBER}-${sha12}" in body
    assert "run${RUN_ID}-a${ATTEMPT}" in body
    upload = next(s for s in steps(job) if "upload-artifact@" in str(s.get("uses")))
    assert upload["with"]["retention-days"] == 14
    assert upload["with"]["if-no-files-found"] == "error"
    assert upload["with"]["name"] == "${{ steps.identity.outputs.artifact_name }}"
    assert str(upload["with"]["path"]).count("package_zip") == 2  # ZIP + external digest


def test_pr_build_never_runs_pio_test_before_packaging() -> None:
    """CI-T03: `pio test` uses a separate build directory in its own job."""
    job = load("firmware-pr")["jobs"]["firmware-build"]
    assert not any("pio test" in str(s.get("run", "")) for s in steps(job))
    host = load("firmware-pr")["jobs"]["firmware-host-tests"]
    assert any("pio test -d firmware -e native" in str(s.get("run", "")) for s in steps(host))


def test_pr_build_validates_the_package_and_runs_the_packaged_check() -> None:
    job = load("firmware-pr")["jobs"]["firmware-build"]
    body = "\n".join(str(s.get("run", "")) for s in steps(job))
    assert "python -m tools.firmware.package" in body
    assert "install.py\" check" in body or "install.py' check" in body
    assert "--release-kind pr" in body
    assert "--pr-number" in body


@pytest.mark.parametrize("name", ["firmware-pr", "firmware-main"])
def test_no_write_credentials_outside_publish(name: str) -> None:
    """CI-T12: only the main publish job may write."""
    for job_name, job in load(name)["jobs"].items():
        permissions = job.get("permissions")
        if (name, job_name) == ("firmware-main", "publish"):
            assert permissions == {"contents": "write", "actions": "read"}
        else:
            assert permissions is None, f"{name}:{job_name} must inherit read-only"
        body = "\n".join(
            [str(s.get("run", "")) for s in steps(job)]
            + [str(s.get("uses", "")) for s in steps(job)]
        )
        if (name, job_name) != ("firmware-main", "publish"):
            assert "secrets." not in body, f"{name}:{job_name} must receive no secrets"
            assert "GITHUB_TOKEN" not in body


# ---------------------------------------------------------------------------
# firmware-main specifics
# ---------------------------------------------------------------------------


def test_main_builds_the_event_sha_and_publishes_only_on_canonical_push() -> None:
    """CI-T05 / CI-T06 preconditions."""
    workflow = load("firmware-main")
    on = triggers(workflow)
    assert on["push"]["branches"] == ["main"]
    for check in STABLE_CHECKS + STAGE_1_13_CHECKS:
        checkout = steps(workflow["jobs"][check])[0]
        assert checkout["with"]["ref"] == "${{ github.sha }}"
    publish = workflow["jobs"]["publish"]
    assert publish["needs"] == list(STABLE_CHECKS)
    condition = " ".join(str(publish["if"]).split())
    assert "github.repository == 'Zensor-lab/vdog'" in condition
    assert "github.ref == 'refs/heads/main'" in condition
    assert "github.event_name == 'push'" in condition
    assert "${{" not in str(publish["name"])


def test_main_never_promotes_a_pr_artifact() -> None:
    """CI-T05: only the publish job downloads, and only its own run's artifact."""
    workflow = load("firmware-main")
    for job_name, job in workflow["jobs"].items():
        refs = uses(job)
        downloads = [r for r in refs if "download-artifact@" in r]
        if job_name == "publish":
            assert len(downloads) == 1
        else:
            assert not downloads, f"{job_name} must rebuild from source"
    publish = workflow["jobs"]["publish"]
    download = next(s for s in steps(publish) if "download-artifact@" in str(s.get("uses")))
    assert download["with"]["run-id"] == "${{ github.run_id }}"
    assert download["with"]["repository"] == "${{ github.repository }}"
    assert download["with"]["name"] == "${{ needs.firmware-build.outputs.artifact-name }}"


def test_main_groups_per_sha_without_cancelling() -> None:
    """CI-T13: two rapid merges each keep their publish chance."""
    concurrency = load("firmware-main")["concurrency"]
    assert concurrency["group"] == "firmware-main-${{ github.sha }}"
    assert concurrency["cancel-in-progress"] is False


def test_main_publish_uses_the_tested_publish_module_with_the_event_sha() -> None:
    publish = load("firmware-main")["jobs"]["publish"]
    body = "\n".join(str(s.get("run", "")) for s in steps(publish))
    assert "python -m tools.firmware.publish" in body
    assert '--expected-sha "$GITHUB_SHA"' in body
    assert "python -m tools.firmware.validate_package" in body
    assert "sha256sum -c" in body
    assert "--allow-" not in body  # no bypass flag is ever passed


def test_publish_locates_the_bundle_without_assuming_the_artifact_layout() -> None:
    """upload-artifact v4 roots inputs at their least common ancestor.

    The only publish path must not depend on that detail: it finds the ZIP by
    name, verifies the digest beside it, and hands that exact path to publish.
    """
    publish = load("firmware-main")["jobs"]["publish"]
    locate = next(s for s in steps(publish) if s.get("id") == "locate")
    body = str(locate["run"])
    assert 'find bundle -type f -name "$PACKAGE_ZIP"' in body
    assert 'dir="$(dirname "$zip")"' in body
    assert '(cd "$dir" && sha256sum -c "$PACKAGE_ZIP.sha256")' in body
    assert 'zip_path=%s' in body                      # handed on via the step output
    assert locate["env"]["PACKAGE_ZIP"] == "${{ needs.firmware-build.outputs.package-zip }}"
    # Nothing may hard-code a flat "bundle/<zip>" path any more.
    assert 'zip="bundle/' not in body
    assert "bundle/${{" not in body
    published = str(steps(publish)[-1]["run"])
    assert 'zip="${{ steps.locate.outputs.zip_path }}"' in published
    assert "--zip \"$zip\"" in published


def test_main_package_job_checks_lockfiles() -> None:
    """Round-2 F1/F2: both drift checks run through the tested module, not
    inline grep/regex (tests/test_check_lockfiles.py exercises it against
    the real committed lockfiles on every PR)."""
    job = load("firmware-main")["jobs"]["firmware-package-tests"]
    body = "\n".join(str(s.get("run", "")) for s in steps(job))
    assert "git diff --exit-code -- firmware/dependencies.lock" in body
    assert "python -m tools.firmware.check_lockfiles" in body
    assert "--component-lock firmware/dependencies.lock" in body
    assert (
        "--installer-lock tools/firmware/installer/requirements-installer.lock"
        in body
    )
    # the two dead inline checks must not come back: the version-range grep
    # (rejected the valid committed component lock) and the inline
    # requirements-installer regex heredoc.
    assert "grep -nE" not in body
    assert "re.fullmatch" not in body
    # uv still verifies the pinned hashes on the interpreter itself.
    assert "requirements-installer.lock" in body
    assert "--require-hashes" in body


def test_pr_package_job_runs_clean_hash_locked_installer_smoke() -> None:
    """D-02: PR CI must run the same hash-locked installer install as main.

    A lockfile whose hashes drift must fail a PR, not only a main push:
    the PR job creates a fresh venv, installs with ``--require-hashes``,
    and smoke-imports esptool/serial from that clean environment.
    """
    job = load("firmware-pr")["jobs"]["firmware-package-tests"]
    body = "\n".join(str(s.get("run", "")) for s in steps(job))
    assert 'uv venv --python "$VDOG_PYTHON" "$RUNNER_TEMP/installer-env-check"' in body
    assert 'VIRTUAL_ENV="$RUNNER_TEMP/installer-env-check" uv pip install' in body
    assert "--require-hashes -r tools/firmware/installer/requirements-installer.lock" in body
    assert '"$RUNNER_TEMP/installer-env-check/bin/python" -c' in body
    assert "import esptool, serial" in body
    assert "esptool.__version__" in body
    assert (
        "--installer-lock tools/firmware/installer/requirements-installer.lock" in body
    )
    # Parity with main: the same commands appear in the main package job.
    main_job = load("firmware-main")["jobs"]["firmware-package-tests"]
    main_body = "\n".join(str(s.get("run", "")) for s in steps(main_job))
    for needle in (
        'uv venv --python "$VDOG_PYTHON" "$RUNNER_TEMP/installer-env-check"',
        "--require-hashes -r tools/firmware/installer/requirements-installer.lock",
        "import esptool, serial",
    ):
        assert needle in body, needle
        assert needle in main_body, needle


def test_both_workflows_build_the_same_pinned_toolchain() -> None:
    pr, main = load("firmware-pr"), load("firmware-main")
    for check in STABLE_CHECKS:
        assert pr["jobs"][check]["runs-on"] == main["jobs"][check]["runs-on"]
        assert pr["jobs"][check]["timeout-minutes"] == main["jobs"][check]["timeout-minutes"]
    for name, workflow in (("firmware-pr", pr), ("firmware-main", main)):
        env = workflow["env"]
        assert env["VDOG_PYTHON"] == "3.12", name
        assert env["VDOG_PLATFORMIO_CORE"] == "6.2.0", name
        build = "\n".join(str(s.get("run", "")) for s in steps(workflow["jobs"]["firmware-build"]))
        assert "platformio==${VDOG_PLATFORMIO_CORE}" in build, name
        assert "pio run -d firmware -e vdog_xiao_sense_proto" in build, name
        assert "-t size" in build, name
        assert "requirements-dev.lock" in build, name


# ---------------------------------------------------------------------------
# Stage 1.13 WP-4: new jobs, static gates, X-01..X-13 / SKIPPED assertions
# ---------------------------------------------------------------------------


@pytest.mark.parametrize("name", sorted(WORKFLOWS))
def test_stage_1_13_jobs_exist_with_constant_names_and_parity(name: str) -> None:
    workflow = load(name)
    assert set(workflow["jobs"]) >= set(STABLE_CHECKS) | set(STAGE_1_13_CHECKS)
    assert "firmware-static-gates" not in workflow["jobs"]
    for check in STAGE_1_13_CHECKS:
        job = workflow["jobs"][check]
        assert job["name"] == check
        assert "${{" not in str(job["name"])
        assert job["runs-on"] == "ubuntu-24.04"
        assert job["timeout-minutes"] == (
            45 if check == "firmware-embedded-build-only" else 15
        )


def test_stage_1_13_job_parity_between_pr_and_main() -> None:
    pr, main = load("firmware-pr"), load("firmware-main")
    for check in STAGE_1_13_CHECKS:
        assert pr["jobs"][check]["runs-on"] == main["jobs"][check]["runs-on"]
        assert pr["jobs"][check]["timeout-minutes"] == main["jobs"][check][
            "timeout-minutes"
        ]


STATIC_GATE_STEPS = [
    ("Core purity gate", "check_core_purity.py"),
    ("Board config gate", "check_board_config.py"),
    ("Stack usage gate", "check_stack_usage.py"),
    ("ELF denylist gate", "check_elf_denylist.py"),
]


@pytest.mark.parametrize("name", sorted(WORKFLOWS))
def test_firmware_build_has_four_named_static_gate_steps_in_order(name: str) -> None:
    steps_list = steps(load(name)["jobs"]["firmware-build"])
    build_idx = next(
        i for i, s in enumerate(steps_list) if "pio run -d firmware -e vdog_xiao_sense_proto" in str(s.get("run", ""))
    )
    gate_idx = [
        i for i, s in enumerate(steps_list)
        if any(s.get("name") == title for title, _ in STATIC_GATE_STEPS)
    ]
    assert len(gate_idx) == 4, f"{name} must have exactly four named static-gate steps"
    assert all(i > build_idx for i in gate_idx)
    assert [steps_list[i]["name"] for i in gate_idx] == [t for t, _ in STATIC_GATE_STEPS]
    for i, (_, script) in zip(gate_idx, STATIC_GATE_STEPS):
        assert script in str(steps_list[i].get("run", "")), (name, script)
    board = str(steps_list[gate_idx[1]].get("run", ""))
    assert "--sdkconfig firmware/.pio/build/vdog_xiao_sense_proto/config/sdkconfig.json" in board
    assert "--board seeed_xiao_esp32s3" in board
    assert 'uv run --python "$VDOG_PYTHON" python firmware/scripts/check_stack_usage.py' in str(
        steps_list[gate_idx[2]].get("run", ""))
    elf = str(steps_list[gate_idx[3]].get("run", ""))
    assert "check_elf_denylist.py" in elf
    assert "firmware/.pio/build/vdog_xiao_sense_proto/firmware.elf" in elf
    assert "elf_denylist_baseline_473f8f29.txt" in elf


@pytest.mark.parametrize("name", sorted(WORKFLOWS))
def test_host_tests_assert_all_e2e_cases_and_1304(name: str) -> None:
    host = "\n".join(
        str(s.get("run", "")) for s in steps(load(name)["jobs"]["firmware-host-tests"])
    )
    assert "pio test -d firmware -e native >" in host
    assert 'tee "$RUNNER_TEMP/native-tests.log"' not in host
    assert "test_e2e_x${n}_" in host
    assert "1304" in host
    assert "test_e2e_x01_*..test_e2e_x13_*" in host


@pytest.mark.parametrize("name", sorted(WORKFLOWS))
def test_embedded_job_asserts_13_skipped_and_build_only_wording(name: str) -> None:
    job = load(name)["jobs"]["firmware-embedded-build-only"]
    body = "\n".join(str(s.get("run", "")) for s in steps(job))
    assert "pio test -d firmware -e vdog_xiao_sense_proto" in body
    assert "--without-uploading --without-testing" in body
    assert "BUILD-only — compiled embedded tests were NOT executed on hardware" in body
    assert "vdog_xiao_sense_proto:${suite} [SKIPPED]" in body
    for suite in (
        "test_vdog_board", "test_vdog_capture", "test_vdog_console_rx",
        "test_vdog_core", "test_vdog_hash", "test_vdog_mem",
        "test_vdog_ota_confirm", "test_vdog_recovery", "test_vdog_sd",
        "test_vdog_sd_led", "test_vdog_segment", "test_vdog_sensor",
        "test_vdog_straps",
    ):
        assert suite in body


@pytest.mark.parametrize("name", sorted(WORKFLOWS))
def test_inspect_job_uses_pinned_lockfile(name: str) -> None:
    body = "\n".join(
        str(s.get("run", "")) for s in steps(load(name)["jobs"]["inspect-tests"])
    )
    assert 'uv run --python "$VDOG_PYTHON"' in body
    assert "--with-requirements tools/firmware/requirements-dev.lock" in body
    assert "pytest tools/inspect/tests -q" in body


PINNED_UV_VERSION = "0.9.28"


@pytest.mark.parametrize("name", sorted(WORKFLOWS))
def test_every_setup_uv_step_pins_the_exact_uv_version(name: str) -> None:
    count = 0
    for job_name, job in load(name)["jobs"].items():
        for step in steps(job):
            if str(step.get("uses", "")).startswith("astral-sh/setup-uv@"):
                count += 1
                assert step.get("with", {}).get("version") == PINNED_UV_VERSION, (
                    f"{name}:{job_name} setup-uv must pin version {PINNED_UV_VERSION}")
    assert count >= 5


@pytest.mark.parametrize("name", sorted(WORKFLOWS))
def test_inspect_job_requires_pytest_summary_and_redacts_paths(name: str) -> None:
    body = "\n".join(
        str(s.get("run", "")) for s in steps(load(name)["jobs"]["inspect-tests"])
    )
    # The pytest -q summary must be REQUIRED (fail if missing), not `|| true`.
    assert 'grep -Eq "^[0-9]+ passed"' in body
    assert 'missing pytest -q summary line' in body
    assert 'grep -E "^[0-9]+ passed" "$RUNNER_TEMP/inspect-tests.log" || true' not in body
    # Failure diagnostics are path-redacted before printing.
    assert "$RUNNER_TEMP|RUNNER_TEMP" in body
    assert "$HOME|HOME" in body
    assert "$GITHUB_WORKSPACE|WORKSPACE" in body


def test_pr_workflow_contains_no_platformio_cache() -> None:
    assert "actions/cache" not in _RAW["firmware-pr"]
    assert "actions/cache" in _RAW["firmware-main"]


def test_publish_needs_unchanged_by_stage_1_13() -> None:
    publish = load("firmware-main")["jobs"]["publish"]
    assert publish["needs"] == [
        "firmware-build",
        "firmware-host-tests",
        "firmware-package-tests",
    ]


def test_workflow_source_records_ownership_boundaries() -> None:
    """Branch protection on `main` is recorded as active and API-verified."""
    for name in WORKFLOWS:
        text = _RAW[name]
        assert "Branch protection" in text
        assert "is active (verified via the GitHub API)" in text
        assert "enforce_admins=true" in text
        assert "currently unprotected" not in text


# ---------------------------------------------------------------------------
# Round 2 #9: failure-handler diagnostics must not leak absolute paths.
# The handlers are executed verbatim (extracted from the parsed YAML)
# against a controlled failing log containing absolute paths.
# ---------------------------------------------------------------------------

FAILURE_HANDLERS = [
    ("firmware-pr", "firmware-host-tests", "native-tests.log"),
    ("firmware-pr", "firmware-embedded-build-only", "embedded-tests.log"),
    ("firmware-main", "firmware-host-tests", "native-tests.log"),
    ("firmware-main", "firmware-embedded-build-only", "embedded-tests.log"),
]

# Round 3 M3: all six failure handlers (native, embedded, inspect in
# both workflows), including the sed-only inspect handlers.
FAILURE_HANDLERS_ALL = FAILURE_HANDLERS + [
    ("firmware-pr", "inspect-tests", "inspect-tests.log"),
    ("firmware-main", "inspect-tests", "inspect-tests.log"),
]


def _failure_handler(name: str, job: str, log_name: str) -> str:
    for step in steps(load(name)["jobs"][job]):
        run = str(step.get("run", ""))
        if log_name not in run or "sed -E" not in run:
            continue
        if "if ! pio test" not in run and "if ! uv run" not in run:
            continue
        start_if = run.index("if !")
        candidates = [idx for idx in (run.find("grep -E", start_if),
                                      run.find("sed -E", start_if)) if idx != -1]
        if not candidates:
            continue
        start = min(candidates)
        end = run.index("|| true", start) + len("|| true")
        return run[start:end]
    raise AssertionError(f"{name}:{job} has no failure handler for {log_name}")


@pytest.mark.parametrize("name,job,log_name", FAILURE_HANDLERS)
def test_failure_handler_redacts_absolute_paths(
    name: str, job: str, log_name: str, tmp_path: Path
) -> None:
    handler = _failure_handler(name, job, log_name)
    # Structural: the handler pipes through a path-redacting sed, bounded.
    for needle in (
        "sed -E",
        "$RUNNER_TEMP|RUNNER_TEMP",
        "$HOME|HOME",
        "$GITHUB_WORKSPACE|WORKSPACE",
        "s|/home/",
        "s|/Users/",
        "s|/runner/",
        "s|/private/",
        "s|/tmp/",
        "s|/var/",
        "| head -20",
    ):
        assert needle in handler, f"{name}:{job} handler missing {needle}"
    runner_temp = tmp_path / "runner-temp"
    runner_temp.mkdir()
    workspace = tmp_path / "workspace"
    workspace.mkdir()
    home = tmp_path / "home"
    home.mkdir()
    absolute_paths = [
        "/home/runner/work/vdog/firmware/test/x.c:12",
        "/Users/timtang/orca/workspaces/vdog/firmware/test/x.c",
        "/runner/work/vdog/firmware/test/x.c",
        "/private/var/folders/ab/cd/T/vdog/x.c",
        "/tmp/vdog-stack-abc/x.c",
        "/var/tmp/vdog/x.c",
        str(runner_temp / log_name),
        str(workspace / "firmware/test/x.c"),
        str(home / "x.c"),
    ]
    lines = [
        f"vdog_xiao_sense_proto:test_vdog_segment [FAILED] {absolute_paths[i % len(absolute_paths)]}"
        for i in range(25)
    ]
    (runner_temp / log_name).write_text("\n".join(lines) + "\n", encoding="utf-8")
    env = dict(os.environ, RUNNER_TEMP=str(runner_temp), HOME=str(home),
               GITHUB_WORKSPACE=str(workspace))
    proc = subprocess.run(["bash", "-c", handler], capture_output=True,
                          text=True, env=env, cwd=str(tmp_path))
    assert proc.returncode == 0, proc.stdout + proc.stderr
    assert "[FAILED]" in proc.stdout and "test_vdog_segment" in proc.stdout
    assert len(proc.stdout.splitlines()) <= 20  # bounded head -20
    for needle in ("/home/", "/Users/", "/runner/", "/private/", "/tmp/",
                   "/var/", str(tmp_path), str(runner_temp), str(workspace),
                   str(home)):
        assert needle not in proc.stdout, f"{name}:{job} leaked {needle}"
        assert needle not in proc.stderr
    assert "PATH" in proc.stdout or "RUNNER_TEMP" in proc.stdout


@pytest.mark.parametrize("name,job,log_name", FAILURE_HANDLERS_ALL)
def test_failure_handler_redacts_root_level_paths_and_preserves_ratios(
    name: str, job: str, log_name: str, tmp_path: Path
) -> None:
    """Round 3 M3: single-segment root-level paths (/firmware.elf) are
    redacted at line start and after whitespace / :, =, (, ", ', while
    non-path ratios (1304/1304, 1/1304, 6/6, PASS/FAIL) survive."""
    handler = _failure_handler(name, job, log_name)
    # The old second-slash-only fallback must be gone; the new
    # prefix-aware fallback fragments must be present in all six.
    assert "s|/[^[:space:]]*/[^[:space:]]*|PATH|g" not in handler
    for needle in ('s|^/', "([[:space:]])/", "s|'/", "([:(="):
        assert needle in handler, f"{name}:{job} handler missing {needle}"
    runner_temp = tmp_path / "runner-temp"
    runner_temp.mkdir()
    workspace = tmp_path / "workspace"
    workspace.mkdir()
    home = tmp_path / "home"
    home.mkdir()
    nested = "/home/runner/work/vdog/firmware/test/x.c:12"
    variants = [
        f"[FAILED] nested {nested}",
        "[FAILED] /firmware.elf: boom",
        "[FAILED] path=/firmware.elf",
        "[FAILED] (/firmware.elf)",
        '[FAILED] "/firmware.elf"',
        "[FAILED] '/firmware.elf'",
        "[FAILED] a:/firmware.elf b",
        f"[FAILED] {runner_temp / log_name} {workspace}/firmware/test/x.c {home}/x.c",
        "/firmware.elf at line start",
    ]
    lines = []
    for i in range(25):
        line = variants[i % len(variants)]
        if i % 3 == 0:
            line += " 1304/1304 1/1304 6/6 PASS/FAIL"
        lines.append(line)
    (runner_temp / log_name).write_text("\n".join(lines) + "\n", encoding="utf-8")
    env = dict(os.environ, RUNNER_TEMP=str(runner_temp), HOME=str(home),
               GITHUB_WORKSPACE=str(workspace))
    proc = subprocess.run(["bash", "-c", handler], capture_output=True,
                          text=True, env=env, cwd=str(tmp_path))
    assert proc.returncode == 0, proc.stdout + proc.stderr
    assert "[FAILED]" in proc.stdout
    assert len(proc.stdout.splitlines()) <= 20  # bounded head/tail -20
    for needle in ("/firmware.elf", "/home/", "/Users/", "/runner/",
                   "/private/", "/tmp/", "/var/", str(tmp_path),
                   str(runner_temp), str(workspace), str(home)):
        assert needle not in proc.stdout, f"{name}:{job} leaked {needle}"
        assert needle not in proc.stderr
    # Non-path ratios and verdict tokens must not be mangled.
    assert "1304/1304" in proc.stdout
    assert "1/1304" in proc.stdout
    assert "6/6" in proc.stdout
    assert "PASS/FAIL" in proc.stdout
    assert "PATH" in proc.stdout
