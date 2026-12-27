import re

SHM = "/dev/shm"  # nosec B108


class Ramdisk:
    """A directory of the account under ``/dev/shm``, which needs no mount and no root."""

    def __init__(self, host, path: str, size_gib: int):
        # The whole directory is deleted, so it must be one below /dev/shm.
        if not re.fullmatch(rf"{SHM}(/[A-Za-z0-9_-][A-Za-z0-9._-]*)+", path):
            raise ValueError(f"a RAM disk must be a directory under {SHM}, not {path}")
        self._host = host
        self._path = path
        self._size_gib = size_gib

    def create(self):
        self._host.connection.execute_command(
            f"rm -rf {self._path} && mkdir -p {self._path}", shell=True
        )
        free = self._host.connection.execute_command(
            f"df -k --output=avail {SHM} | tail -1; "
            "awk '/^MemAvailable:/ {print $2}' /proc/meminfo",
            shell=True,
        ).stdout.split()
        shm_gib, memory_gib = (int(kib) // 1024**2 for kib in free)
        if min(shm_gib, memory_gib) < self._size_gib:
            self.remove()
            raise RuntimeError(
                f"{self._path} on {self._host.name} needs {self._size_gib} GiB, "
                f"but {SHM} has {shm_gib} GiB free and the host has {memory_gib} GiB of "
                f"available memory: free memory, let root make {SHM} larger, or set a "
                "smaller size in ramdisk of test_config.yaml"
            )

    def remove(self):
        self._host.connection.execute_command(f"rm -rf {self._path}")
