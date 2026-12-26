import os
import sys
from pathlib import Path

# Make `tools.inspect` importable when pytest runs from the repo root and
# also when run from inside tools/ (rootdir varies by invocation).
for _candidate in (Path(__file__).resolve().parents[3], Path.cwd()):
    if (_candidate / "tools" / "inspect" / "__init__.py").is_file():
        sys.path.insert(0, str(_candidate))
        break

# Keep the tests' own package importable as `tests` siblings.
sys.path.insert(0, str(Path(__file__).resolve().parent))

os.environ.setdefault("PYTHONDONTWRITEBYTECODE", "1")
