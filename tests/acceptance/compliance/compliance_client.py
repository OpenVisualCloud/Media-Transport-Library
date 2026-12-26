import logging
import os
import time

import requests

logger = logging.getLogger(__name__)

# How long to wait for LIST to analyze an uploaded PCAP.
REPORT_WAIT_S = 60

# How long to wait for LIST to analyse a PCAP again with an SDP: it re-ingests every
# stream, which a shared LIST can take minutes for (doc/development/perf_compare.md
# §4.6).
SDP_ANALYSIS_WAIT_S = 180

# How many seconds a re-analysis gets to publish a report distinct from the one
# it replaces. Measured at 3 ms on an idle EBU LIST 2.2.2; the margin is for a
# loaded one, and the wait ends as soon as the new report appears.
REANALYSIS_TIMEOUT = 10

# How many seconds EBU LIST gets to re-analyse one stream and answer the PUT
# that asked for it. Measured at 0.4 s for a 4 s audio capture. The answer can
# also never come: LIST 2.2.2 only logs an exception its audio analysis raises.
# The PATCH of an SDP gets as long, though LIST answers it before it analyses.
STREAM_REANALYSIS_TIMEOUT = 60


def no_verdict_reason(report):
    """Return why *report* carries no compliance verdict, or None if it has one.

    Neither shape may fall through to the ordinary verdict: an analyzed report
    with no streams has ``not_compliant_streams == 0``, which would otherwise
    read as "compliant" about a capture that held nothing to judge.
    """
    if not report:
        return (
            "EBU LIST report is unavailable or was never analyzed, so compliance "
            "was not evaluated."
        )
    if not report.get("streams"):
        return (
            "EBU LIST analyzed the capture but found no ST 2110 streams in it, so "
            "there was no compliance verdict to give. Most often the transmitter "
            "was not running for the capture window, the sniffer port does not "
            "see the stream, or the capture filter's destination IP does not "
            "match it."
        )
    return None


def execute_with_password(connection, command, **kwargs):
    """Run *command*, an upload_pcap.py call, on *connection* with EBU_PASSWORD on
    its standard input: mfd_connect logs each command line, and a pytest log is a
    public artifact."""
    try:
        return connection.execute_command(
            command, input_data=f"{os.environ['EBU_PASSWORD']}\n", **kwargs
        )
    except Exception as e:
        # pytest prints the arguments of a frame, and the frames below hold the password.
        raise e.with_traceback(None) from None


class PcapComplianceClient:
    def __init__(
        self,
        ebu_ip,
        user,
        pcap_file=None,
        pcap_id=None,
        proxies={"http": "", "https": "", "ftp": ""},
    ):
        """
        Initialize the client. EBU_PASSWORD of the environment is the password of *user*.
        """
        self.ebu_ip = ebu_ip
        self.user = user
        self.pcap_file = pcap_file
        self.proxies = proxies
        self.pcap_id = pcap_id
        self.token = None
        self.session = requests.Session()
        self.session.trust_env = False  # Do not use system proxy settings
        self.authenticate()

    def authenticate(self):
        """
        Authenticate with the EBU server and store the access token.
        """
        url = f"http://{self.ebu_ip}/auth/login"
        headers = {"Content-Type": "application/json"}
        data = {"username": self.user, "password": os.environ["EBU_PASSWORD"]}
        try:
            response = self.session.post(
                url, headers=headers, json=data, verify=False, proxies=self.proxies
            )
        except requests.RequestException as e:
            # As in execute_with_password(): the frames of requests hold the body.
            raise e.with_traceback(None) from None
        response.raise_for_status()
        self.token = response.json().get("content", {}).get("token")
        if not self.token:
            raise Exception("Authentication failed: No token received.")

    def upload_pcap(self):
        """
        Upload the PCAP file to the EBU server and store the returned UUID.
        Returns the UUID of the uploaded PCAP.
        """
        url = f"http://{self.ebu_ip}/api/pcap"
        headers = {"Authorization": f"Bearer {self.token}"}
        if self.pcap_file:
            with open(self.pcap_file, "rb") as f:
                files = {
                    "pcap": (
                        os.path.basename(self.pcap_file),
                        f,
                        "application/vnd.tcpdump.pcap",
                    )
                }
                response = self.session.put(
                    url,
                    headers=headers,
                    files=files,
                    verify=False,
                    proxies=self.proxies,
                )
            response.raise_for_status()
            self.pcap_id = response.json().get("uuid")
        if not self.pcap_id:
            raise Exception("Upload failed: No UUID received.")
        return self.pcap_id

    def download_report(self, wait_s=REPORT_WAIT_S):
        """
        Download the compliance report for the uploaded PCAP file.
        returns the report as a JSON object, or False if LIST has not analyzed
        the PCAP within *wait_s* seconds.

        LIST analyzes an idle PCAP in about a second, but it is shared by every
        runner, so a busy one can take far longer: the wait backs off from 1 s
        to 10 s between polls, until *wait_s* has passed.
        """
        if not self.pcap_id:
            raise ValueError("No PCAP ID available to download report.")
        url = f"http://{self.ebu_ip}/api/pcap/{self.pcap_id}/report?type=json"
        headers = {"Authorization": f"Bearer {self.token}"}
        start = time.monotonic()
        deadline = start + wait_s
        delay = 1
        attempts = 0
        while True:
            attempts += 1
            try:
                response = self.session.get(
                    url,
                    headers=headers,
                    verify=False,
                    proxies=self.proxies,
                    timeout=max(1, min(10, deadline - time.monotonic())),
                )
                # EBU LIST may return 404 until the report is generated.
                if response.status_code != 404:
                    response.raise_for_status()
                    report = response.json()
                    if report.get("analyzed", False):
                        return report
            except (requests.ConnectionError, requests.Timeout) as e:
                logger.warning("EBU LIST report poll %d failed: %s", attempts, e)
            if time.monotonic() + delay > deadline:
                break
            time.sleep(delay)
            delay = min(delay * 2, 10)

        logger.error(
            "Report is unavailable or not analyzed after %d attempts in %.0f s",
            attempts,
            time.monotonic() - start,
        )
        return False

    def reanalyze(self, previous=None):
        """Re-run the analysis on the PCAP already held by the server.

        EBU LIST queues its stream pre-processor a path without waiting for the
        upload to reach disk, so a busy analyser can read zero packets and still
        mark the PCAP analyzed. That empty report is terminal -- polling longer
        cannot improve it -- but the uploaded file is complete, so re-analyzing
        it in place recovers the streams without transferring the capture again.

        *previous* is the report being replaced, used to tell the fresh one
        apart from it. Returns the report of the fresh analysis, in the same
        shape :meth:`download_report` returns.
        """
        if not self.pcap_id:
            raise ValueError("No PCAP ID available to reanalyze.")
        url = f"http://{self.ebu_ip}/api/pcap/{self.pcap_id}/reanalyze"
        headers = {"Authorization": f"Bearer {self.token}"}
        response = self.session.put(
            url, headers=headers, verify=False, proxies=self.proxies
        )
        response.raise_for_status()
        # The pre-processor clears ``analyzed`` when it claims the request, but
        # not necessarily before the first poll, so a poll can still return the
        # report being replaced. The fresh one is told apart by capture_date,
        # which a dropped ingest leaves at 0 and a real analysis fills in. If
        # none ever appears the capture really holds no stream, and the report
        # in hand is the right answer -- so this waits, it does not fail.
        stale = (previous or {}).get("capture_date")
        report = self.download_report()
        for _ in range(REANALYSIS_TIMEOUT):
            if not report or report.get("capture_date") != stale:
                break
            time.sleep(1)
            report = self.download_report()
        return report

    def reanalyze_audio(self, report, media_specific):
        """Re-analyse each audio stream of *report* as *media_specific*.

        An audio packet does not carry its sampling rate, so EBU LIST assumes
        48 kHz and derives the packet time from that: it reads a 96 kHz stream
        as 2 ms packets and fails its TS-DF, packet interval and RTP timestamp
        checks on a clock running at half the real rate. This sends the
        correction LIST's own "stream needs info" dialog sends, and LIST
        replies only once it has re-analysed the stream.

        Returns the fresh report, or *report* when LIST already read every
        audio stream as *media_specific*.
        """
        url = f"http://{self.ebu_ip}/api/pcap/{self.pcap_id}"
        headers = {"Authorization": f"Bearer {self.token}"}
        # The stream documents as stored, which the PUT below replaces whole.
        # LIST's per-stream GET answers 404 for an audio stream.
        response = self.session.get(
            f"{url}/streams/", headers=headers, verify=False, proxies=self.proxies
        )
        response.raise_for_status()
        misread = [
            stream
            for stream in response.json()
            if stream.get("media_type") == "audio"
            and stream.get("media_specific") != media_specific
        ]
        for stream in misread:
            logger.info(
                "EBU LIST read audio stream %s as %s; re-analysing it as %s",
                stream["id"],
                stream.get("media_specific"),
                media_specific,
            )
            stream["media_specific"] = media_specific
            # LIST picks the audio analyser by this, not by media_specific.
            stream["full_media_type"] = f"audio/{media_specific['encoding']}"
            response = self.session.put(
                f"{url}/stream/{stream['id']}/help",
                headers=headers,
                json=stream,
                verify=False,
                proxies=self.proxies,
                timeout=STREAM_REANALYSIS_TIMEOUT,
            )
            response.raise_for_status()
        # No poll, unlike reanalyze(): pi-list's api/pcap.js answers this PUT
        # only after pcapSingleStreamIngest has stored the re-analysis.
        return self.download_report() if misread else report

    def reanalyze_with_sdp(self, sdp):
        """Re-analyse the PCAP with *sdp*, which names the media type of its streams.

        EBU LIST detects no ST 2110-22 stream by itself and marks it needs_info; it
        analyses one that an SDP names, as video/jxsv. LIST deletes the streams and
        analyses the PCAP again, so this waits until it lists them again, none still
        ready or under analysis, for SDP_ANALYSIS_WAIT_S at most.

        Returns the fresh report, or False when LIST took longer.
        """
        url = f"http://{self.ebu_ip}/api/pcap/{self.pcap_id}"
        headers = {"Authorization": f"Bearer {self.token}"}
        response = self.session.patch(
            url,
            headers=headers,
            json={"sdps": [sdp]},
            verify=False,
            proxies=self.proxies,
            timeout=STREAM_REANALYSIS_TIMEOUT,
        )
        response.raise_for_status()
        deadline = time.monotonic() + SDP_ANALYSIS_WAIT_S
        while time.monotonic() < deadline:
            try:
                response = self.session.get(
                    f"{url}/streams/",
                    headers=headers,
                    verify=False,
                    proxies=self.proxies,
                    timeout=max(1, min(10, deadline - time.monotonic())),
                )
                response.raise_for_status()
                states = [s.get("state") for s in response.json()]
                if states and not {"ready", "on_going_analysis"} & set(states):
                    return self.download_report()
            except (requests.ConnectionError, requests.Timeout) as e:
                logger.warning("EBU LIST stream poll failed: %s", e)
            time.sleep(1)
        logger.error("EBU LIST did not analyse the PCAP with its SDP in time")
        return False

    def check_compliance(self, report):
        """
        Check the compliance result from the downloaded report.
        Returns ``(verdict, report)``, the verdict being True if compliant,
        False if non-compliant, and None when the report carries no verdict at
        all -- see :func:`no_verdict_reason`.
        """
        if no_verdict_reason(report):
            return None, report

        streams = report["streams"]
        not_compliant_streams = report.get("not_compliant_streams", 1)
        unknown_media_streams = [
            (idx, stream)
            for idx, stream in enumerate(streams)
            if stream.get("media_type") == "unknown"
        ]

        is_compliant = not_compliant_streams == 0
        if is_compliant and unknown_media_streams:
            is_compliant = False

        if not is_compliant:
            if not_compliant_streams and not_compliant_streams > 0:
                logger.warning(
                    "Compliance report indicates non-compliance: not_compliant_streams=%s",
                    not_compliant_streams,
                )
            if unknown_media_streams:
                stream_refs = []
                for idx, stream in unknown_media_streams:
                    stream_id = (
                        stream.get("id")
                        or stream.get("stream_id")
                        or stream.get("uuid")
                        or idx
                    )
                    stream_refs.append(str(stream_id))
                logger.warning(
                    "Compliance report indicates non-compliance: %s stream(s) with unknown media_type (ids=%s)",
                    len(unknown_media_streams),
                    ", ".join(stream_refs),
                )

        return is_compliant, report

    def delete_pcap(self, pcap_id=None):
        """
        Delete the PCAP file and its report from the EBU server.
        If pcap_id is not provided, uses self.pcap_id.
        """
        if pcap_id is None:
            pcap_id = self.pcap_id
        if not pcap_id:
            raise ValueError("No PCAP ID provided for deletion.")
        url = f"http://{self.ebu_ip}/api/pcap/{pcap_id}"
        headers = {"Authorization": f"Bearer {self.token}"}
        response = self.session.delete(
            url, headers=headers, verify=False, proxies=self.proxies
        )
        if response.status_code == 200:
            logger.info(f"PCAP {pcap_id} deleted successfully from EBU server.")
            return True
        else:
            logger.error(
                f"Failed to delete PCAP {pcap_id}: {response.status_code} {response.text}"
            )
            return False
