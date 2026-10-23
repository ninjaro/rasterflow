"""Opt-in process observation for the existing real-SVG executable host.

Rendezvous is outside workload timers. No renderer callback, counter IPC,
operation heartbeat, inferred gap sample or production scheduler hook is added.
"""

import subprocess
import time


class WorkloadMonitor:
    def __init__(self, executable, directory, interval_ms, capacity, timeout):
        self.executable = str(executable)
        self.directory = directory
        self.interval_ms = interval_ms
        self.capacity = capacity
        self.deadline = time.monotonic() + timeout
        self.pid = None
        self.watcher = None
        self.files = []
        self.completed_count = None
        self.released = False

    def host_text(self):
        return (self.directory / "stderr").read_text()

    def samples(self):
        path = self.directory / "monitor.stdout"
        return path.read_text().count("] state=") if path.exists() else 0

    def wait(self, predicate, process):
        while not predicate():
            if "monitor-host unavailable\n" in self.host_text():
                raise RuntimeError("host Monitor endpoint unavailable; rendering is independent")
            if process.poll() is not None:
                raise RuntimeError("workload exited before observation rendezvous")
            if self.watcher is not None and self.watcher.poll() is not None:
                raise RuntimeError("watcher exited before observation rendezvous")
            if time.monotonic() >= self.deadline:
                raise RuntimeError("observation controller timeout; see monitor/host logs")
            time.sleep(0.01)

    def start(self, process):
        self.pid = process.pid
        self.wait(lambda: "monitor-host ready\n" in self.host_text(), process)
        # Discovery is read-only; do it before the one supported watcher attaches.
        discovery = subprocess.run([self.executable, "--list"], capture_output=True, text=True,
                                   timeout=max(0.001, self.deadline - time.monotonic()))
        (self.directory / "discovery.stdout").write_text(discovery.stdout)
        (self.directory / "discovery.stderr").write_text(discovery.stderr)
        if discovery.returncode or not any(line.startswith(f"{process.pid}\t") for line in discovery.stdout.splitlines()):
            raise RuntimeError("host not present in compatible Monitor discovery")
        for name in ("monitor.stdout", "monitor.stderr"):
            self.files.append((self.directory / name).open("w"))
        self.watcher = subprocess.Popen(
            [self.executable, "--pid", str(process.pid), "--interval-ms", str(self.interval_ms),
             "--history", str(self.capacity)], stdout=self.files[0], stderr=self.files[1])
        self.wait(lambda: self.samples() > 0, process)
        process.stdin.write("run\n")
        process.stdin.flush()

    def tick(self, process):
        if not self.released and "monitor-host complete\n" in self.host_text():
            if self.completed_count is None:
                self.completed_count = self.samples()
            if self.samples() > self.completed_count:
                process.stdin.write("finish\n")
                process.stdin.flush()
                self.released = True
        if self.watcher.poll() is not None and process.poll() is None:
            raise RuntimeError("watcher failed or detached during workload")

    def finish(self):
        code = self.watcher.wait(timeout=max(0.001, self.deadline - time.monotonic()))
        if not self.released:
            raise RuntimeError(f"observation incomplete: watcher exit {code}")
        text = (self.directory / "monitor.stdout").read_text()
        if "process exited;" not in text or "history retained=" not in text:
            raise RuntimeError("missing watcher exit/history evidence")
        if "STALLED" in text or "DEGRADED" in text or "AWAITING_HEARTBEAT" in text:
            raise RuntimeError("process-only host was assigned an unexpected progress claim")
        if "no progress coverage" not in text or "cpu=unavailable" not in text:
            raise RuntimeError("missing unmonitored-domain/unknown-CPU diagnostics")
        diagnostics = (self.directory / "monitor.stderr").read_text()
        missing = diagnostics.count("observation=sample_unavailable\n")
        if code != (1 if missing else 0) or any(line != f"monitor: PID {self.pid} observation=sample_unavailable" for line in diagnostics.splitlines()):
            raise RuntimeError(f"watcher failure {code}: {diagnostics}")
        return {"returncode": code, "samples": self.samples(),
                "unavailable_samples": missing,
                "status": "incomplete_resource_evidence" if missing else "observed",
                "progress_coverage": "none; process observations only"}

    def close(self):
        if self.watcher is not None and self.watcher.poll() is None:
            self.watcher.terminate()
            try:
                self.watcher.wait(timeout=5)
            except subprocess.TimeoutExpired:
                self.watcher.kill()
                self.watcher.wait()
        for stream in self.files:
            stream.close()
