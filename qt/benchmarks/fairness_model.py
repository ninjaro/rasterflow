"""Test-only bounded-bypass admission model, never imported by Rasterflow.

The ordinary rank mirrors Core. The dependency DAG and non-preemptible executor
are explicit experiment inputs, not a rendering/cache simulator or time predictor.
B is a protection trigger; earlier protected predecessors can add admissions.
"""

from dataclasses import asdict, dataclass
import math


@dataclass(frozen=True)
class Work:
    key: str
    source: str
    operation: int  # prepare=0, inspect=1, catalog=2, raster=3
    bytes: int
    duration_us: int  # measured worker elapsed wall time, not CPU time
    parent: str | None = None
    estimate_us: int = 1000  # Core's initial advisory rank, NOT measured duration
    element: str = ""
    render_options: str = ""


@dataclass(frozen=True)
class Intent:
    owner: str
    target: str
    required: bool = True
    priority: int = 0
    deadline_us: int | None = None
    expected_use_us: int | None = None
    mode: str = "unspecified"  # inert label: no fairness exemption


@dataclass
class Progress:
    ticket: int
    bypasses: int = 0
    protected: int | None = None
    started_at: int = 0


@dataclass
class Running:
    sequence: int
    key: str
    finish: int
    canceled: bool = False


class Policy:
    def __init__(self, work, workers, budget, bound):
        if type(workers) is not int or workers < 1 or type(budget) is not int or budget < 0:
            raise ValueError("explicit worker count and nonnegative in-flight budget required")
        if bound is not None and (type(bound) is not int or bound < 1):
            raise ValueError("positive finite bypass bound or None baseline required")
        self.work = {w.key: w for w in work}
        if len(self.work) != len(work):
            raise ValueError("work identities must be unique")
        for w in work:
            if (type(w.bytes) is not int or w.bytes < 0 or type(w.duration_us) is not int
                    or w.duration_us < 0 or w.operation not in range(4) or w.estimate_us < 0):
                raise ValueError("invalid operation cost/resource input")
            self.chain(w.key)  # validates missing dependencies and cycles
        self.workers, self.budget, self.bound = workers, budget, bound
        self.now = 0
        self.intents = {}
        self.progress = {}
        self.completed = set()
        self.running = {}
        self.queued = {}
        self.ticket = self.protection = self.sequence = 0
        self.reservation = None
        self.draining = set()
        self.admissions = []
        self.deliveries = []
        self.retired = []
        self.checkpoints = []
        self.maximum_waiting = self.maximum_live = self.peak_bytes = self.drain_blocks = 0

    def chain(self, key):
        result = []
        while key is not None:
            if key in result or key not in self.work:
                raise ValueError("missing/cyclic operation dependency")
            result.append(key)
            key = self.work[key].parent
        return result

    def next_for(self, intent):
        return next((k for k in reversed(self.chain(intent.target)) if k not in self.completed), None)

    def _ready(self):
        for intent in self.intents.values():
            key = self.next_for(intent)
            if key is not None:
                self.queued.setdefault(key, self.now)

    def refresh(self, intent):
        if intent.target not in self.work:
            raise ValueError("unknown target")
        old = self.intents.get(intent.owner)
        if old and (old.target != intent.target or old.required != intent.required):
            self._retire(intent.owner, "replaced")
        self.intents[intent.owner] = intent
        if intent.required and intent.target not in self.completed and intent.owner not in self.progress:
            self.ticket += 1
            self.progress[intent.owner] = Progress(self.ticket, started_at=self.now)
        self.maximum_live = max(self.maximum_live, len(self.progress))
        self._cancel_unused()
        self._ready()

    def _retire(self, owner, reason):
        progress = self.progress.pop(owner, None)
        if progress:
            self.retired.append({"owner": owner, "time": self.now, "reason": reason, **asdict(progress)})

    def cancel(self, owner):
        self.intents.pop(owner, None)
        self._retire(owner, "withdrawn")
        self._cancel_unused()

    def _cancel_unused(self):
        needed = {k for i in self.intents.values() for k in self.chain(i.target)}
        for key, job in self.running.items():
            if key not in needed:
                job.canceled = True  # returning owners cannot revive this job
        self.queued = {k: v for k, v in self.queued.items() if k in needed}

    def candidates(self):
        grouped = {}
        for intent in self.intents.values():
            key = self.next_for(intent)
            if key is not None and key not in self.running:
                grouped.setdefault(key, []).append(intent)
        return grouped

    def _rank(self, key, owners):
        required = [i for i in owners if i.required]
        work = self.work[key]
        # Core filters speculative hints for required preparation/raster work;
        # inspection currently aggregates live hints across both classes.
        ranked = required if required and work.operation in (0, 3) else owners
        adjustment = 0 if work.operation == 0 else work.estimate_us
        latest = min((max(-2**63, i.deadline_us - adjustment) for i in ranked if i.deadline_us is not None), default=math.inf)
        expected = min((max(-2**63, i.expected_use_us - adjustment) for i in ranked if i.expected_use_us is not None), default=math.inf)
        return (not required, -max(i.priority for i in ranked), latest, expected,
                self.queued[key], -len(ranked), work.source, work.element,
                work.render_options, work.operation, key)

    def _protected(self, owners):
        return min((self.progress[i.owner].protected for i in owners
                    if i.owner in self.progress and self.progress[i.owner].protected is not None), default=math.inf)

    def _fits(self, key):
        return (len(self.running) < self.workers
                and sum(self.work[k].bytes for k in self.running) + self.work[key].bytes <= self.budget)

    def _nonconflicting(self, key):
        # Existing finite jobs drain. New jobs may occupy only the residual
        # capacity after reserving one worker and the protected operation's bytes.
        others = [k for k in self.running if self.running[k].sequence not in self.draining]
        return (len(others) + 1 <= self.workers - 1
                and sum(self.work[k].bytes for k in others) + self.work[key].bytes
                <= self.budget - self.work[self.reservation].bytes)

    def dispatch(self):
        self.maximum_waiting = max(self.maximum_waiting, sum(
            any(i.required for i in owners) for k, owners in self.candidates().items()
            if self.work[k].bytes <= self.budget))
        while len(self.running) < self.workers:
            waiting = {k: owners for k, owners in self.candidates().items()
                       if self.work[k].bytes <= self.budget}
            self.maximum_waiting = max(self.maximum_waiting, sum(any(i.required for i in owners) for owners in waiting.values()))
            if not waiting:
                return
            ordered = sorted(waiting, key=lambda k: (self._protected(waiting[k]), self._rank(k, waiting[k])))
            protected = next((k for k in ordered if self._protected(waiting[k]) != math.inf), None)
            if protected is not None and not self._fits(protected):
                if self.reservation != protected:
                    self.reservation = protected
                    self.draining = {r.sequence for r in self.running.values()}
            else:
                self.reservation = None
                self.draining.clear()
            chosen = next((k for k in ordered if self._fits(k)
                           and (self.reservation is None or self._nonconflicting(k))), None)
            if chosen is None:
                if self.reservation is not None:
                    self.drain_blocks += 1
                return
            owners = waiting[chosen]
            required = any(i.required for i in owners)
            # Speculation cannot pass a feasible runnable required obligation,
            # even when only speculative work currently fits occupied capacity.
            if not required and any(any(i.required for i in v) for v in waiting.values()):
                return
            self.sequence += 1
            self.running[chosen] = Running(self.sequence, chosen, self.now + self.work[chosen].duration_us)
            self.admissions.append({"key": chosen, "time": self.now, "required": required,
                                    "owners": sorted(i.owner for i in owners),
                                    "protection": None if self._protected(owners) == math.inf else self._protected(owners),
                                    "reserved_bytes": self.work[chosen].bytes,
                                    "queued_at": self.queued[chosen],
                                    "required_age_us": {i.owner: self.now - self.progress[i.owner].started_at
                                                        for i in owners if i.owner in self.progress}})
            self.peak_bytes = max(self.peak_bytes, sum(self.work[k].bytes for k in self.running))
            if required:
                bypassed = [i for k, group in waiting.items() if k != chosen
                            and k != self.reservation and not self._fits(k)
                            for i in group if i.required]
                for intent in sorted(bypassed, key=lambda i: self.progress[i.owner].ticket):
                    progress = self.progress[intent.owner]
                    progress.bypasses += 1
                    if self.bound is not None and progress.bypasses >= self.bound and progress.protected is None:
                        self.protection += 1
                        progress.protected = self.protection
            if chosen == self.reservation:
                self.reservation = None
                self.draining.clear()

    def finish(self, key):
        job = self.running.pop(key)
        if not job.canceled:
            self.completed.add(key)
        for owner, intent in self.intents.items():
            if intent.target in self.completed and owner in self.progress:
                self.deliveries.append({"owner": owner, "time": self.now,
                                        **asdict(self.progress[owner])})
                self._retire(owner, "complete")
        self._ready()

    def snapshot(self):
        return {"time": self.now, "progress": {k: asdict(p) for k, p in sorted(self.progress.items())},
                "completed": sorted(self.completed), "running": sorted(self.running)}


def replay(work, events, workers, budget, bound):
    """Deterministic counterfactual replay. Completions precede same-time inputs.

    Qt/worker costs are fixed inputs across policies, not predicted durations.
    The finite suffix drains after arrivals stop; checkpoints retain prefix facts.
    """
    policy = Policy(work, workers, budget, bound)
    times = [e["time"] for e in events]
    if times != sorted(times) or any(type(t) is not int or t < 1 for t in times):
        raise ValueError("ordered positive integral event times required")
    position = 0
    while position < len(events) or policy.running:
        now = min(events[position]["time"] if position < len(events) else math.inf,
                  min((r.finish for r in policy.running.values()), default=math.inf))
        policy.now = now
        for job in sorted(list(policy.running.values()), key=lambda j: (j.finish, j.sequence)):
            if job.finish == now:
                policy.finish(job.key)
        while position < len(events) and events[position]["time"] == now:
            event = events[position]
            if event["action"] == "refresh":
                policy.refresh(Intent(**event["intent"]))
            elif event["action"] == "cancel":
                policy.cancel(event["owner"])
            elif event["action"] == "checkpoint":
                policy.checkpoints.append(policy.snapshot())
            elif event["action"] == "limits":
                if event["workers"] < 1 or event["budget"] < 0:
                    raise ValueError("invalid changed limits")
                policy.workers, policy.budget = event["workers"], event["budget"]
            else:
                raise ValueError("unknown trace input")
            position += 1
        policy.dispatch()
    # Fully blocked or individually infeasible obligations remain visibly live.
    return policy

def oracle_fixture():
    return ("one alpha 1 0 - - 1\n"
            "two beta 1 2 50 - 1\n"
            "three gamma 1 2 40 - 1\n"
            "four delta 1 2 40 30 1\n"
            "five epsilon 1 2 40 30 1\n"
            "six epsilon 1 2 40 30 1\n"
            "seven zeta 0 99 0 0 1\n"
            "eight eta 1 -1 - - 1\n")


def model_oracle(text):
    rows = [line.split() for line in text.splitlines()]
    work = [Work(key, key, 3, 62500, 1) for key in dict.fromkeys(row[1] for row in rows)]
    policy = Policy(work, 1, 2**64 - 1, None)
    for owner, key, required, priority, deadline, expected, queued in rows:
        policy.now = int(queued)
        policy.refresh(Intent(owner, key, bool(int(required)), int(priority),
                              None if deadline == "-" else int(deadline),
                              None if expected == "-" else int(expected)))
    while policy.candidates() or policy.running:
        policy.now += 1
        policy.dispatch()
        for key in list(policy.running):
            policy.finish(key)
    return [a["key"] for a in policy.admissions]
