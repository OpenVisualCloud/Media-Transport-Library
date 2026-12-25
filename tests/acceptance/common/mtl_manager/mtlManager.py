import logging
import os

from mfd_connect.exceptions import ConnectionCalledProcessError
from mtl_engine.const import MTL_MANAGER_EXE
from mtl_engine.root_steps import as_root, pkill_cmd, root_unless

logger = logging.getLogger(__name__)

RUN_DIR = "/var/run/imtl"  # of MTL_MANAGER_SOCK_PATH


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
        # A host set up by mtl_host_setup runs MtlManager as mtl-manager.service.
        # The suite runs the MtlManager of the build under test instead: it stops
        # the service while it runs, and starts it again in stop().
        self.service_was_active = False

    def _stop_service(self):
        connection = self.host.connection
        result = connection.execute_command(
            "systemctl is-active -q mtl-manager.service", expected_return_codes=None
        )
        if result.return_code == 0:
            logger.info("Stopping mtl-manager.service for the run of the suite")
            result = connection.execute_command(
                as_root("systemctl stop mtl-manager.service"),
                expected_return_codes=None,
            )
            if result.return_code != 0:
                raise RuntimeError(
                    f"mtl-manager.service runs on {self.host.name}, and the test account "
                    f"cannot stop it ({(result.stderr or '').strip()}): the host must "
                    "stop it before the tests"
                )
            self.service_was_active = True

    def _restart_service(self):
        if self.service_was_active:
            logger.info("Starting mtl-manager.service again")
            self.host.connection.execute_command(
                as_root("systemctl start mtl-manager.service"),
                expected_return_codes=None,
            )
            self.service_was_active = False

    def start(self):
        """
        Starts the MtlManager process on the remote host, as root only when the
        account cannot make the socket in RUN_DIR.
        Returns True if started successfully, False otherwise.
        """
        if not self.mtl_manager_process or not self.mtl_manager_process.running:
            connection = self.host.connection
            try:
                self._stop_service()
                cmd = root_unless(self.host, f"-w {RUN_DIR}", self.exe)
                logger.info(f"Running command on host {self.host.name}: {cmd}")
                self.mtl_manager_process = connection.start_process(
                    cmd, stderr_to_stdout=True
                )

                if not self.mtl_manager_process.running:
                    err = self.mtl_manager_process.stderr_text
                    logger.error(f"MtlManager failed to start. Error output:\n{err}")
                    self._restart_service()
                    return False
                logger.info(
                    f"MtlManager started with PID {self.mtl_manager_process.pid}."
                )
                return True
            except ConnectionCalledProcessError as e:
                logger.error(f"Failed to start MtlManager: {e}")
                self._restart_service()
                return False
        else:
            logger.info("MtlManager is already running.")
            return True

    def stop(self, restore_service=True):
        """
        Stops the MtlManager process on the remote host.
        First attempts to gracefully stop the process if it's tracked,
        then falls back to pkill if needed.
        With restore_service=False, mtl-manager.service stays stopped until a
        later stop() of the session end: a test that needs no MtlManager.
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
                if restore_service:
                    self._restart_service()
                return
            except Exception as e:
                logger.warning(
                    f"MtlManager direct kill failed ({e}); falling back to pkill"
                )

        # Fallback to pkill if the process object is not available or the above failed
        connection = self.host.connection
        try:
            logger.info("Stopping MtlManager using pkill (fallback)...")
            connection.execute_command(pkill_cmd("TERM", "MtlManager"), shell=True)
            logger.info("MtlManager stopped (via pkill).")
        except ConnectionCalledProcessError as e:
            logger.error(f"Failed to stop MtlManager via pkill: {e}")
        if restore_service:
            self._restart_service()
