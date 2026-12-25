import pytest

from tools.inspect.paths import UsageError, check_out_dir, resolve_input


def test_paths_rejects_out_dir_inside_input(tmp_path):
    clip = tmp_path / "clip"
    clip.mkdir()
    with pytest.raises(UsageError):
        check_out_dir(str(clip / "out"), [clip])


def test_paths_rejects_missing_input(tmp_path):
    with pytest.raises(UsageError):
        resolve_input(str(tmp_path / "nope"), kind="dir")


def test_paths_rejects_symlinked_out_dir(tmp_path):
    real = tmp_path / "real"; real.mkdir()
    link = tmp_path / "link"; link.symlink_to(real, target_is_directory=True)
    with pytest.raises(UsageError):
        check_out_dir(str(link), [])
