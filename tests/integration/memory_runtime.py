"""A stand-in for the installed memory runtime, laid out as the launcher unpacks it."""
import os
from pathlib import Path
import shutil
import subprocess
import sys
import venv


def make_runtime(runtime, source):
    """Give `runtime` a Python whose skink_memory service is `source`.

    It's a real Python, so the agent's own command line runs, on every system."""
    home = Path(runtime) / "python"
    if os.name == "nt":
        # A virtual environment keeps python.exe in Scripts, and the runtime doesn't.
        # Copy the interpreter, and point it at the standard library it came with.
        base = Path(sys.base_prefix)
        packages = home / "Lib/site-packages"
        packages.mkdir(parents=True)
        python = home / "python.exe"
        shutil.copy(base / "python.exe", python)
        for library in [*base.glob("python*.dll"), *base.glob("vcruntime*.dll")]:
            shutil.copy(library, home)
        (home / "python._pth").write_text(
            f"{base / 'Lib'}\n{base / 'DLLs'}\nLib\\site-packages\n", encoding="utf-8")
    else:
        venv.create(home, symlinks=True)
        python = home / "bin/python3.12"
        if not python.exists():
            python.symlink_to(sys.executable)
        packages = home / f"lib/python{sys.version_info[0]}.{sys.version_info[1]}/site-packages"
    package = packages / "skink_memory"
    package.mkdir()
    (package / "__init__.py").touch()
    (package / "service.py").write_text(source, encoding="utf-8")
    (package / "cli.py").write_text(
        "import runpy\ndef main():\n    runpy.run_module('skink_memory.service')\n")
    # The agent discards the service's errors, so show a broken stand-in here.
    subprocess.run([python, "-I", "-B", "-c", "import skink_memory.cli"], check=True)
