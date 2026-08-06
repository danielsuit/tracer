# Trace Quality Harness — Design

**Supersedes parts of `sentiment-plan.md`.** That plan assumed a fixed 184-session corpus and
~550 labeled episodes, and its three main recommendations were consequences of that assumption.
With a large and growing corpus, all three flip:

| `sentiment-plan.md` said | At scale |
|---|---|
| Cut rung 3 — fine-tuning won't beat frozen embeddings at n=550 | **Fine-tune.** It wins decisively past ~5k labels |
| Defer the C integration | **Build it.** Scoring becomes a hot path |
| One-shot scripts | **Build the harness.** Labeling is now continuous, not an event |

Still valid: episode-level units (§2), the four-axis rubric (§3), session-grouped splits (§7), the
heuristic prefilter (§4a), and the leakage trap. Those don't change.

---

## 1. The core idea: a cascade judge

The naive approach is "label everything with a frontier model." At 50k episodes × ~4k tokens that's
200M input tokens — real money, and it doesn't get cheaper as the corpus grows.

The naive alternative is "label everything with a cheap model." That's cheap and it silently caps
your ceiling: the distilled model can never exceed its teacher, and you have no way to know how
good the teacher is.

**Do both, asymmetrically:**

```
                    ┌──────────────────────────────────────┐
   all episodes ───▶│  BULK JUDGE — GLM 5.2                │──▶ label + confidence
                    │  100% coverage, high throughput      │
                    └──────────────────────────────────────┘
                                     │
                    ┌────────────────┴─────────────────────┐
                    │  ARBITER — Claude Opus 5             │
   3–5% of  ───────▶│  · stratified calibration sample     │──▶ gold-ish labels
   episodes         │  · GLM low-confidence band           │    + agreement metrics
                    │  · GLM self-inconsistency cases      │
                    └──────────────────────────────────────┘
```

The arbiter is 3–5% of volume, so it costs ~5% of what full frontier labeling would, while giving
you the one thing bulk-only labeling can't: **a continuous measurement of how much you can trust
your bulk labels.**

**What the arbiter buys you, concretely:**

1. **Agreement metric.** Cohen's κ between GLM and Opus, per rubric axis, recomputed every batch.
   If κ drops below ~0.6 on any axis, something changed — GLM version, your rubric, or the trace
   distribution — and you find out immediately instead of after training on a month of bad labels.
2. **Bias correction.** Judges have systematic tilts. If GLM scores `execution` a consistent +0.4
   above Opus, you learn that from the overlap sample and correct for it, rather than baking it in.
3. **Hard-case labels.** Route GLM's uncertain episodes to the arbiter. These are exactly the
   boundary examples that are worth ~5× a random label.

**Routing rule for the arbiter:**

```python
def needs_arbiter(ep, glm_result, rng):
    if rng.random() < 0.03:                      return "calibration"   # random stratified sample
    if 0.35 <= glm_result.keep_prob <= 0.65:     return "boundary"      # GLM is unsure
    if glm_result.self_consistency_std > 1.0:    return "unstable"      # GLM disagrees with itself
    return None
```

`self_consistency_std` comes from sampling GLM 3× at nonzero temperature and taking the standard
deviation of its scores. Cheap, and it's a far better uncertainty estimate than asking a model to
rate its own confidence (which is poorly calibrated on every model I'd trust you to use).

---

## 2. Provider adapter

Write the judge behind an interface from day one. You will swap models — GLM will version-bump,
you'll want to A/B a different bulk judge, and the arbiter tier is a different API entirely.

```python
# harness/judges/base.py
from dataclasses import dataclass
from typing import Protocol

@dataclass(frozen=True)
class Verdict:
    clarity: int; execution: int; resolution: int; density: int
    reason: str
    judge_id: str          # "glm-5.2@rubric-v3"
    raw: dict

class Judge(Protocol):
    judge_id: str
    def score_batch(self, episodes: list[dict]) -> dict[str, Verdict]: ...   # keyed by episode hash
```

### Bulk judge — GLM 5.2

GLM is served over an OpenAI-compatible API, so use the `openai` client with a `base_url` override.
**Confirm the exact base URL and model string against your gateway** — your traces record the model
as `gw-glm-5.2`, which looks like your own gateway's alias rather than the upstream name.

```python
# harness/judges/glm.py
from openai import OpenAI
import os, json, concurrent.futures as cf

class GLMJudge:
    judge_id = "glm-5.2"

    def __init__(self, rubric: str, model="glm-5.2", samples=3):
        self.client = OpenAI(
            api_key=os.environ["GLM_API_KEY"],
            base_url=os.environ["GLM_BASE_URL"],   # your gateway
        )
        self.rubric, self.model, self.samples = rubric, model, samples

    def _one(self, ep):
        # n>1 gives the self-consistency signal used for arbiter routing
        r = self.client.chat.completions.create(
            model=self.model,
            n=self.samples,
            temperature=0.6,
            response_format={"type": "json_schema", "json_schema": RUBRIC_SCHEMA},
            messages=[
                {"role": "system", "content": self.rubric},
                {"role": "user", "content": render_episode(ep)},
            ],
        )
        return [json.loads(c.message.content) for c in r.choices]

    def score_batch(self, episodes):
        with cf.ThreadPoolExecutor(max_workers=32) as pool:
            return dict(zip(
                (e["hash"] for e in episodes),
                pool.map(self._one, episodes),
            ))
```

Two notes:
- If your GLM endpoint doesn't support strict `json_schema`, fall back to
  `{"type": "json_object"}` plus your own Pydantic validation and a one-shot repair retry. Do not
  regex prose — a malformed judge output should be a retry, not a silent zero.
- Throughput is the point of this tier. Thread it wide (32–64 concurrent) and let rate limits be
  the governor. Reuse one client; don't construct per-request.

### Arbiter — Claude Opus 5

Use the Batch API (50% off, results keyed by `custom_id`, arrives within the hour) and put the
rubric in a cached system prefix. Opus 5's minimum cacheable prefix is 512 tokens, so rubric plus
a few worked examples clears it; cache reads bill at ~0.1× input.

```python
# harness/judges/claude.py
import anthropic
from anthropic.types.message_create_params import MessageCreateParamsNonStreaming
from anthropic.types.messages.batch_create_params import Request

class ClaudeArbiter:
    judge_id = "claude-opus-5"

    def __init__(self, rubric):
        self.client = anthropic.Anthropic()
        self.rubric = rubric

    def submit(self, episodes):
        return self.client.messages.batches.create(requests=[
            Request(
                custom_id=e["hash"],
                params=MessageCreateParamsNonStreaming(
                    model="claude-opus-5",
                    max_tokens=2048,
                    system=[{"type": "text", "text": self.rubric,
                             "cache_control": {"type": "ephemeral"}}],
                    output_config={"format": {"type": "json_schema",
                                              "schema": RUBRIC_SCHEMA}},
                    messages=[{"role": "user", "content": render_episode(e)}],
                ),
            ) for e in episodes
        ]).id

    def collect(self, batch_id):
        # poll batches.retrieve(batch_id).processing_status == "ended", then:
        # results arrive in ANY order — always key by custom_id, never position
        return {r.custom_id: parse(r) for r in self.client.messages.batches.results(batch_id)
                if r.result.type == "succeeded"}
```

Don't set `thinking` to `disabled` on Opus 5 for this — it's on by default and the judgment quality
is worth it. Do give `max_tokens` headroom, since thinking and response share that budget.

---

## 3. State store

The harness must be **idempotent and resumable**. You'll interrupt runs, hit rate limits, and
re-export overlapping traces constantly. SQLite, one file, checked into nothing.

```sql
CREATE TABLE episode (
  hash          TEXT PRIMARY KEY,   -- sha256 of canonical serialized episode
  session_id    TEXT NOT NULL,
  ep_index      INTEGER NOT NULL,
  source        TEXT,               -- claude | codex | ...
  project       TEXT,
  agent_model   TEXT,
  first_seen    TEXT NOT NULL,
  payload       TEXT NOT NULL       -- serialized episode text
);

CREATE TABLE verdict (
  hash          TEXT NOT NULL REFERENCES episode(hash),
  judge_id      TEXT NOT NULL,      -- "glm-5.2"
  rubric_ver    TEXT NOT NULL,      -- "v3"
  clarity INTEGER, execution INTEGER, resolution INTEGER, density INTEGER,
  keep_prob     REAL,
  consistency   REAL,               -- stdev across n samples; NULL for arbiter
  reason        TEXT,
  created_at    TEXT NOT NULL,
  PRIMARY KEY (hash, judge_id, rubric_ver)
);

CREATE TABLE human_label (              -- the golden set. never trained on.
  hash          TEXT PRIMARY KEY REFERENCES episode(hash),
  clarity INTEGER, execution INTEGER, resolution INTEGER, density INTEGER,
  labeler       TEXT, notes TEXT, created_at TEXT
);

CREATE TABLE model_run (
  run_id        TEXT PRIMARY KEY,
  trained_at    TEXT, rubric_ver TEXT, n_train INTEGER,
  metrics       TEXT,               -- JSON: PR-AUC, P@k, kappa-vs-human
  promoted      INTEGER DEFAULT 0
);
```

The `hash` is load-bearing. Content-hash the canonical episode serialization so a re-export of the
same session never re-judges. `tracer` already emits stable `session_id`s, but content hashing also
survives you changing how episodes are segmented — a segmenter change produces new hashes and
correctly triggers re-judging.

`(hash, judge_id, rubric_ver)` as the verdict key means: multiple judges per episode coexist
naturally (that's the whole cascade), and a rubric revision creates a new label generation instead
of silently mixing incompatible labels. **Never train across rubric versions.**

---

## 4. Pipeline

```
tracer export -o traces/
        ▼
harness ingest traces/        # segment → hash → upsert episode; skip known hashes
        ▼
harness prefilter             # heuristic auto-negatives (§4a of sentiment-plan.md); never judged
        ▼
harness judge --tier bulk     # GLM on everything unjudged at current rubric_ver
        ▼
harness judge --tier arbiter  # Opus on the §1 routing selection
        ▼
harness calibrate             # κ per axis, bias deltas, drift report → fail loudly
        ▼
harness train                 # if ≥ N new labels since last run
        ▼
harness promote               # only if it beats incumbent on the golden set
```

Each stage is resumable and reads its work queue from SQLite. Run it on a cron or a
post-export hook; there is no state outside the DB and the model registry.

---

## 5. The model, at scale

The ladder from `sentiment-plan.md` collapses once you have real label volume:

| Labels | What actually wins |
|---|---|
| < 1k | Frozen 8B embedding + logistic regression |
| 1k–10k | **Fine-tuned ModernBERT-base**, 8k context, full episodes |
| 10k+ | ModernBERT-large, or LoRA on a 1–4B decoder with a classification head |

Fine-tune the encoder. Concretely:

- **Multi-task head, not binary.** Predict all four rubric axes as ordinal regression plus the
  derived `keep`. Four supervision signals from the same forward pass, and when the model is wrong
  you can see *which axis* it misread. This alone is worth a couple of points and a lot of
  debuggability.
- **Soft targets.** Train against the judge's score distribution (from the 3 GLM samples), not a
  hardened label. Standard distillation — the disagreement carries information about difficulty.
- **Sample weighting.** Arbiter-labeled episodes get 3–5× weight. Human-labeled get 10×, or hold
  them out entirely as golden (recommended).
- **Full episodes, no truncation.** ModernBERT handles 8k; you have GPUs. The truncation rules in
  `sentiment-plan.md` §5b existed for a compute budget you no longer have.
- **Concat structured features** into the classifier head alongside the pooled encoder output.
  `repeat_tool_rate` and `tool_error_rate` are strong and nearly free; don't make the encoder
  rediscover them from text.

Keep the leakage rule from §4a: heuristically-labeled episodes stay out of training and act as an
inference-time prefilter instead.

---

## 6. Promotion gate

The single most valuable thing in the harness, and the easiest to skip.

A new model replaces the incumbent **only if** it beats it on a frozen human-labeled golden set:

- Golden set: ~300 episodes, blind-labeled by you, stratified across score range and across
  `source` / `project` / era. Grows by ~50 per quarter. **Never used for training or tuning.**
- Gate: new run must beat incumbent on **P@50% retention** by a margin exceeding the bootstrap CI.
  Not accuracy, not F1 — the metric that matches how you actually use the model.
- Also gate on subgroup regressions: if overall improves but `source=codex` degrades by >5 points,
  block and investigate. With 15 codex sessions today and more coming, that subgroup will be
  systematically underrepresented in training.

Without this gate, "more data" silently becomes "more drift," and you find out six months later.

---

## 7. Cost model

Per 10k episodes at ~4k input tokens each (40M tokens):

| Tier | Volume | Cost |
|---|---|---|
| Heuristic prefilter | ~35% | $0 |
| GLM 5.2 bulk (×3 samples) | 100% | plug in your gateway's rate — order of magnitude below frontier |
| **Opus 5 arbiter, batched** | **~4% (400 eps, 1.6M tok)** | **~$4 input + output; call it under $10** |
| Training | per run | GPU-hours you already have |

Claude Opus 5 is $5/$25 per MTok, halved on the Batch API, and the cached rubric prefix bills at
~0.1× on reads. The arbiter tier is cheap *because it's 4%* — that's the entire design argument.
Scale to 100k episodes and the arbiter is still under $100.

Cheap enough that the real constraint is GLM throughput and your rate limits, not budget. Which is
the right problem to have.

---

## 8. Drift monitoring

New traces are not i.i.d. with old ones — you change tools, models, projects, and habits. Track and
alarm on:

- **Judge agreement** (κ, GLM vs Opus, per axis) — the health check for the label supply.
- **Score distribution shift** — PSI or KS between the current export's scores and the training
  distribution. A jump means the model is extrapolating.
- **Prefilter hit rate** — a sudden change means your traces changed shape, or the segmenter broke.
- **Per-`source` and per-`project` keep rates** — catches a new agent whose traces the model
  systematically misjudges.

Any of these tripping should block promotion and page you, not silently degrade.

---

## 9. Build order

| # | Deliverable | Notes |
|---|---|---|
| 1 | `rubric.md` v1 + `RUBRIC_SCHEMA` | Version it. Everything keys off this. |
| 2 | Episode segmenter + content hashing | Edge cases in `sentiment-plan.md` §2. Eyeball 20 by hand. |
| 3 | SQLite store + `ingest` | Idempotent upsert; skip known hashes |
| 4 | `Judge` protocol + GLM adapter | Thread wide; validate/repair malformed output |
| 5 | Claude arbiter adapter + routing | Batch API, key by `custom_id` |
| 6 | `calibrate` — κ, bias deltas, drift report | **Build before training anything** |
| 7 | Golden set: 300 blind human labels | The slow step. Start it early, do 50/week. |
| 8 | Trainer: ModernBERT multi-task + structured | Grouped CV by session |
| 9 | `promote` gate | Blocks bad models from shipping |
| 10 | `score.py` sidecar; then ONNX in `src/score.c` | C integration now earns its place |

Steps 1–6 are the harness and are the durable asset. Step 8 is a day, and you'll redo it several
times as labels accumulate — which is fine, because by then it's one command.

**Build step 6 before step 8.** Calibration is what tells you whether GLM is a good enough teacher
to be worth distilling. If κ against Opus comes back at 0.4, you don't have a modeling problem —
you have a rubric problem, and training would just launder it.
