"""Stage 1.11 desktop inspection and metrics tools (stdlib only)."""

__version__ = "1.11.0"
__all__ = ["__version__"]

if __name__ == "inspect":
    # This package shadows the stdlib `inspect` module when a script in
    # tools/ is run directly (sys.path[0] == tools/). Delegate to the real
    # stdlib module so `import inspect` keeps working in that case.
    import sys as _sys
    import sysconfig as _sysconfig
    from importlib.machinery import SourceFileLoader as _Loader

    _stdlib_inspect = _Loader(
        "inspect", _sysconfig.get_path("stdlib") + "/inspect.py").load_module()
    globals().update(vars(_stdlib_inspect))
    _sys.modules["inspect"] = _stdlib_inspect
    del _sys, _sysconfig, _Loader, _stdlib_inspect
