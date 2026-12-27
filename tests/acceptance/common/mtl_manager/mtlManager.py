import logging
import os
import threading
import time
from collections import deque

from mfd_connect.exceptions import ConnectionCalledProcessError
from mtl_engine.const import MTL_MANAGER_EXE

logger = logging.getLogger(__name__)


class MtlManager:
    """
    Class to manage the lifecycle of the MtlManager process on a remote host.

    Attributes:
        host: Host object containing a .connection attribute for remote command execution.
        mtl_manager_process: The running MtlManager process object (if started).
    """

    def __init__(self, host, mtl_path=""):
        """
        Initialize the MtlManager with a host object.
        :param host: Host object with a .connection attribute.
        :param mtl_path: Root path of MTL repo (used to resolve binary path).
        """
        self.host = host
        if mtl_path:
            self.exe = os.path.join(mtl_path, MTL_MANAGER_EXE)
        else:
            self.exe = MTL_MANAGER_EXE
        self.mtl_manager_process = None
        self._output = deque()

    def take_output(self) -> str:
        """Return what MtlManager printed since the last call."""
        return "".join(self._output.popleft() for _ in range(len(self._output)))

    def start(self):
        """
        Starts the MtlManager process on the remote host.
        Returns True if started successfully, False otherwise.
        """
        if not self.mtl_manager_process or not self.mtl_manager_process.running:
            connection = self.host.connection
            # A new MtlManager takes the socket away from the one that runs.
            pid = connection.execute_command(
                "pgrep -x -u root MtlManager", expected_return_codes=None
            ).stdout.split()
            if pid:
                raise RuntimeError(
                    f"MtlManager of root runs already on {self.host.name} (PID {pid[0]}). "
                    "Stop it first: sudo systemctl stop mtl-manager.service, or "
                    "sudo pkill -x MtlManager"
                )
            try:
                cmd = self.exe
                logger.info(f"Running command on host {self.host.name}: {cmd}")
                self.mtl_manager_process = connection.start_process(
                    cmd, stderr_to_stdout=True
                )
                time.sleep(1)  # it exits when it cannot make its socket
                if not self.mtl_manager_process.running:
                    err = self.mtl_manager_process.stdout_text
                    logger.error(f"MtlManager failed to start. Error output:\n{err}")
                    return False
                threading.Thread(
                    target=self._output.extend,
                    args=(self.mtl_manager_process.get_stdout_iter(),),
                    daemon=True,
                ).start()
                logger.info(
                    f"MtlManager started with PID {self.mtl_manager_process.pid}."
                )
                return True
            except ConnectionCalledProcessError as e:
                logger.error(f"Failed to start MtlManager: {e}")
                return False
        else:
            logger.info("MtlManager is already running.")
            return True

    def stop(self):
        """
        Stops the MtlManager process on the remote host.
        First attempts to gracefully stop the process if it's tracked,
        then falls back to pkill if needed.
        """
        # Skip the slow ``process.stop()`` graceful path entirely. It calls
        # the underlying mfd_connect process .wait() which can block on the
        # default 60 s timeout when MtlManager doesn't exit on its own. The
        # pkill path below is reliable and finishes in <100 ms; for an MtlManager
        # that holds no NIC/VFIO state, SIGKILL is safe at session teardown.
        if self.mtl_manager_process and self.mtl_manager_process.running:
            try:
                logger.info("Stopping MtlManager via direct kill (fast path)...")
                self.mtl_manager_process.kill(wait=2)
                logger.info("MtlManager stopped successfully.")
                return
            except Exception as e:
                logger.warning(
                    f"MtlManager direct kill failed ({e}); falling back to pkill"
                )

        # Fallback to pkill if the process object is not available or the above failed
        connection = self.host.connection
        try:
            logger.info("Stopping MtlManager using pkill (fallback)...")
            connection.execute_command(
                "pkill -TERM -x MtlManager", expected_return_codes=None
            )
            logger.info("MtlManager stopped (via pkill).")
        except ConnectionCalledProcessError as e:
            logger.error(f"Failed to stop MtlManager via pkill: {e}")
