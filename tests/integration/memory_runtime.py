"""A stand-in for the installed memory runtime, laid out as the launcher unpacks it."""
import os
from pathlib import Path
import shutil
import sys
import venv


def make_runtime(runtime, source):
    """Give `runtime` a Python whose skink_memory service is `source`.

    It's a real Python, so the agent's own command line runs, on every system."""
    home = Path(runtime) / "python"
    venv.create(home, symlinks=os.name != "nt")
    if os.name == "nt":
        shutil.copy(home / "Scripts/python.exe", home / "python.exe")
        packages = home / "Lib/site-packages"
    else:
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
