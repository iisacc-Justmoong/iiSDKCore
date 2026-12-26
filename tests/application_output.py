"""Check the Core entry fixture with a reader that leaves before diagnostics."""
import os
import subprocess
import sys


def closed_reader(executable: str) -> None:
    """A configuration failure must retain its exit code even with no stderr reader."""
    normal = subprocess.run([executable], capture_output=True, timeout=5, check=False)
    if normal.returncode != 1 or normal.stderr != b"Core entry arguments missing\n":
        raise AssertionError(f"unexpected baseline {normal!r}")
    read_end, write_end = os.pipe()
    os.close(read_end)
    try:
        result = subprocess.run([executable], stderr=write_end, stdout=subprocess.PIPE,
                                restore_signals=True, timeout=5, check=False)
    finally:
        os.close(write_end)
    if result.returncode != normal.returncode:
        raise AssertionError(f"closed stderr changed exit code from 1 to {result.returncode}")


if __name__ == "__main__":
    closed_reader(sys.argv[1])
