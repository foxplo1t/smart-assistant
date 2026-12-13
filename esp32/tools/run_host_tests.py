"""Compile and run the board's parsing tests on the PC with g++.

    python esp32/tools/run_host_tests.py
"""
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SOURCES = [ROOT / "hosttest" / "test_main.cpp"] + [ROOT / "src" / f for f in
           ("mime.cpp", "imap_parse.cpp", "body.cpp", "json_lite.cpp", "sorter.cpp", "sha256.cpp",
            "relay_proto.cpp", "writer.cpp", "smtp.cpp", "drafts.cpp", "cal.cpp", "school.cpp", "news.cpp",
            "echo.cpp", "home.cpp", "health.cpp", "accounts.cpp", "guard.cpp", "travel.cpp")]


def main():
    gxx = shutil.which("g++") or shutil.which("clang++")
    if not gxx:
        sys.exit("No g++ or clang++ found on PATH")
    exe = Path(tempfile.gettempdir()) / ("esp_host_tests" + (".exe" if sys.platform == "win32" else ""))
    cmd = [gxx, "-std=c++17", "-Wall", "-Wextra", "-O1", "-fsanitize=undefined" if sys.platform != "win32" else "-g",
           *map(str, SOURCES), "-o", str(exe)]
    subprocess.run(cmd, check=True)
    sys.exit(subprocess.run([str(exe)]).returncode)


if __name__ == "__main__":
    main()
