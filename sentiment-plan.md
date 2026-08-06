# Trace Quality Classifier — Implementation Plan

## 0. Framing

You said "sentiment model." What you actually want is a **quality classifier**: given a trace,
predict whether it's good enough to keep in an exported dataset. Sentiment (positive/negative
affect) is a proxy at best — a trace where the user is delighted can still be a useless training
example, and a trace where the user is frustrated at *themselves* can be excellent. The plan below
builds a quality classifier and uses user-affect signals as **features**, not as the label.

Everything else in this document follows from that.

---

## 1. What the data actually looks like

Measured from `traces/` in this repo (as exported 2026-08-05):

| Quantity | Value |
|---|---|
| Sessions | 184 (169 `claude`, 15 `codex`) |
| Messages | 25,103 |
| User messages | 833 |
| Assistant messages | 24,270 |
| Tool uses | 13,805 |
| Sessions with ≤2 user messages | 98 (53%) |
| Sessions with 0 tool uses | 41 (22%) |
| Median session size | ~220 KB of JSON |
| Largest session | 6.5 MB |

Schema, per line of `sessions.jsonl`:

```jsonc
{
  "session_id": "...", "model": "gw-glm-5.2", "git_branch": "main",
  "agent_version": "2.1.220", "start_time": "...", "end_time": "...",
  "project": "my-app", "source": "claude",
  "messages": [
    {"role": "user",      "content": "...",        "timestamp": "..."},
    {"role": "assistant", "thinking": "...",       "timestamp": "..."},
    {"role": "assistant", "tool_uses": [
        {"tool": "Bash", "input": {...}, "output": {"text": "..."}}
    ], "timestamp": "..."}
  ],
  "stats": {"user_messages": 13, "assistant_messages": 1522, "tool_uses": 717, ...}
}
```

**The size constraint that shapes this whole plan: 184 sessions and 833 user turns is a tiny
dataset.** You cannot train a model from scratch on it. You can:

- Train a linear/GBM classifier on top of a frozen embedding model (works at n≈500).
- Fine-tune a small encoder's head, or LoRA-tune a small encoder (works at n≈1000+, marginal here).
- Distill an LLM judge into either of the above — this is the actual plan.

If you want a genuinely strong model, the plan below also produces the labeling pipeline you'd
re-run against a 10–100× larger export later. Build the pipeline first; the model is the easy part.

---

## 2. Unit of prediction: the episode, not the session

Classify at the **episode** level: one user turn plus every assistant message and tool use that
follows it, up to the next user turn.

Rationale:
- 833 episodes vs. 184 sessions — 4.5× more labeled units from the same data.
- A session is rarely uniformly good or bad. A 1,522-message session contains excellent stretches
  and thrashing stretches; a session-level label throws that away.
- Filtering at the episode level is more useful downstream: you keep the good 60% of a mixed
  session rather than discarding the whole thing.

Roll up to a session score afterward if you need one (`mean`, or `fraction of episodes ≥ threshold`).

**Edge cases in the segmenter:**
- Consecutive user messages with no assistant response between them (common here — interrupts,
  pasted follow-ups): merge them into one episode's prompt.
- `[Request interrupted by user]` appears as a user message. Treat it as an interrupt marker
  attached to the *previous* episode, not as a new episode.
- Trailing assistant messages after the last user turn belong to the last episode.
- Episodes with zero assistant messages are auto-labeled bad (see §4) and excluded from the judge.

---

## 3. Label definition

Binary label `keep ∈ {0,1}`, plus a rubric of sub-scores used to derive it and to debug.

Score each episode 1–5 on four axes:

| Axis | 1 | 5 |
|---|---|---|
| **Task clarity** | User request is vague, a fragment, or an interrupt | Well-specified, self-contained task |
| **Execution quality** | Assistant thrashed, looped, or produced obviously wrong work | Clean, correct, efficient path to the goal |
| **Resolution** | Abandoned, interrupted, unresolved | Task completed and verified |
| **Information density** | Trivial (one-line lookup, `exit`, `ls`) | Non-obvious reasoning or multi-step tool work |

`keep = 1` iff `min(clarity, execution, resolution) ≥ 3` and `density ≥ 3`.

Use `min`, not the mean — a trace with one fatal axis is not rescued by the other three. Tune the
thresholds after you see the score distribution; expect roughly 25–40% keep rate on this corpus
given that half the sessions have ≤2 user messages.

**Write this rubric down as a file (`rubric.md`) before labeling anything.** It is the single input
that both the LLM judge and your human audit consume, and every disagreement you resolve should be
folded back into it.

---

## 4. Labeling pipeline

Three tiers, cheapest first.

### 4a. Heuristic auto-labels (free, covers ~35% of episodes)

Auto-label `keep = 0` without asking a model:

- Episode has zero assistant messages.
- User content is a bare shell/CLI noise token (`exit`, `q`, `clear`, `/clear`, empty).
- Episode ends in `[Request interrupted by user]` with < 2 assistant messages.
- Total episode text < ~200 characters.
- Assistant produced no tool use *and* < 100 characters of text.

Do **not** auto-label anything `keep = 1`. Positive heuristics are where label noise comes from.

> **Critical trap:** whatever you use as a heuristic label, you must *not* also use as a model
> feature. If `was_interrupted` decides the label and is also feature #7, the model learns to read
> feature #7 and you've trained a very expensive `if` statement. Either (a) exclude
> heuristically-labeled episodes from the training set entirely, or (b) drop the heuristic features.
> Option (a) is cleaner; you lose the easy negatives but the model has to learn the hard boundary.
> Recommended: train on judge-labeled episodes only, and apply the heuristics as a **prefilter in
> front of** the model at inference time.

### 4b. LLM judge (the bulk of the labels)

Judge the remaining ~550 episodes with Claude.

**Model:** `claude-opus-5` for the judge. This is the ground truth the small model distills from —
do not economize here. If cost matters more than fidelity, `claude-sonnet-5` is a reasonable
step-down (it's at introductory pricing of $2/$10 per MTok through 2026-08-31), but judge a
100-episode overlap sample with both and check agreement before committing.

**Use the Batch API** (`client.messages.batches.create`) — 50% off, no latency requirement, and
results arrive keyed by `custom_id`. Key by `f"{session_id}:{episode_index}"`.

**Use prompt caching** for the rubric + few-shot examples. The rubric is a stable prefix shared
across every request; put it in `system` with `cache_control: {"type": "ephemeral"}` and the
per-episode content in `messages`. Opus 5's minimum cacheable prefix is 512 tokens, so a
rubric + 3 worked examples clears the bar comfortably. Cache reads are ~0.1× input price.

**Use structured outputs** (`output_config.format`) so the judge returns a parseable object rather
than prose you have to regex. Prefills return a 400 on Opus 5 — don't reach for them.

Cost estimate: ~550 episodes × ~4k tokens average = 2.2M input tokens. At Opus 5 batch rates with
the rubric cached, expect well under $10 for the whole labeling run. Budget for 3–4 runs as you
iterate on the rubric.

```python
# scripts/judge.py (sketch)
import anthropic, json
from anthropic.types.message_create_params import MessageCreateParamsNonStreaming
from anthropic.types.messages.batch_create_params import Request

client = anthropic.Anthropic()
RUBRIC = open("rubric.md").read()

SCHEMA = {
    "type": "object",
    "properties": {
        "clarity":    {"type": "integer", "enum": [1, 2, 3, 4, 5]},
        "execution":  {"type": "integer", "enum": [1, 2, 3, 4, 5]},
        "resolution": {"type": "integer", "enum": [1, 2, 3, 4, 5]},
        "density":    {"type": "integer", "enum": [1, 2, 3, 4, 5]},
        "reason":     {"type": "string"},
    },
    "required": ["clarity", "execution", "resolution", "density", "reason"],
    "additionalProperties": False,
}

def request_for(ep):
    return Request(
        custom_id=f"{ep['session_id']}:{ep['index']}",
        params=MessageCreateParamsNonStreaming(
            model="claude-opus-5",
            max_tokens=2048,
            system=[{"type": "text", "text": RUBRIC,
                     "cache_control": {"type": "ephemeral"}}],
            output_config={"format": {"type": "json_schema", "schema": SCHEMA}},
            messages=[{"role": "user", "content": render_episode(ep)}],
        ),
    )

batch = client.messages.batches.create(requests=[request_for(e) for e in episodes])
# poll batches.retrieve(batch.id).processing_status until "ended",
# then stream batches.results(batch.id) — results arrive in ANY order, key by custom_id.
```

Notes on the judge prompt itself:
- Ask for the four sub-scores and a one-sentence `reason`. Derive `keep` in code, not in the
  prompt — this lets you re-threshold without re-judging.
- Give it 3–5 worked examples spanning the range, in the cached prefix.
- Judge each episode **independently**. Do not batch multiple episodes into one call; scores drift
  toward the batch mean.
- Include session-level context in the rendered episode (project name, agent, position in session)
  but keep it short — it's per-request, so it lands after the cache breakpoint.

### 4c. Human audit (you, ~2 hours)

Hand-label 150 episodes yourself, stratified across the judge's score range. This gives you:

1. **A held-out test set the model never trains on and the judge never touched.** This is the only
   number you should quote about model quality.
2. **A measurement of judge quality.** If judge-vs-you agreement is below ~80%, fix the rubric
   before training anything — you'd be distilling noise.

Do the audit *blind* (don't look at the judge's score first). It takes discipline and it's the
difference between a real evaluation and a self-congratulatory one.

---

## 5. Featurization

Two parallel representations; you'll compare them in §6.

### 5a. Structured features (cheap, interpretable, strong baseline)

Per episode:
- `n_assistant_messages`, `n_tool_uses`, `n_distinct_tools`
- `user_chars`, `assistant_chars`, `thinking_chars`, `tool_output_chars`
- `wall_clock_seconds` (from timestamps), `seconds_per_tool_use`
- `tool_error_rate` — fraction of tool outputs matching error patterns
  (`error`, `Traceback`, `command not found`, non-zero exit, `No such file`)
- `repeat_tool_rate` — fraction of tool calls whose `(tool, input)` duplicates an earlier one in
  the episode. This is your thrash detector and will likely be the strongest single feature.
- `edit_to_read_ratio` — `Edit`/`Write` calls over `Read`/`Grep`/`Glob` calls
- `episode_position` — index / total episodes in session
- `source` (claude/codex), `model`, `project` as categoricals

### 5b. Text embedding

Serialize the episode to text and embed it. Serialization matters more than the embedding model:

```
[USER] <full user message, truncated to 2000 chars>
[ASSISTANT] <text, truncated to 1500 chars>
[TOOL: Bash] <input.command, 300 chars> -> <output.text, first 300 + last 200 chars>
[TOOL: Edit] <input.file_path> (+N lines)
...
[ASSISTANT] <final text, 1500 chars>
```

Rules:
- **Head-and-tail truncation for tool outputs**, never head-only. The error message is usually at
  the end.
- Drop `thinking` from the primary serialization but keep `thinking_chars` as a structured feature.
  Thinking blobs are long and dominate the embedding budget; test adding a truncated version later.
- Elide file contents in `Read` outputs to `<N lines of {ext}>`. They're noise for quality
  assessment and they blow the token budget.
- Cap total serialization at ~1,000 tokens for encoder models, ~4,000 for embedding APIs.

---

## 6. Models — a ladder, not a choice

Build all three. Each takes under an hour once the labels exist, and you need the comparison to
know whether the expensive one is earning its keep.

**Rung 1 — Logistic regression / gradient boosting on structured features (§5a).**
`sklearn.linear_model.LogisticRegression` or `HistGradientBoostingClassifier`. This is your floor.
On a corpus with this much thrash signal, it may be within a few points of anything fancier. If it
is, ship it — it runs in microseconds and has no dependencies.

**Rung 2 — Logistic regression on embeddings (§5b), and on `[embeddings ‖ structured]`.**
Frozen embedding model + linear head. At n≈550 this is the sweet spot: enough capacity to read the
text, few enough parameters not to memorize. The concatenated version usually wins.

**Rung 3 — Fine-tuned small encoder.** ModernBERT-base or DeBERTa-v3-small, classification head,
2–3 epochs, low LR (2e-5), early stopping on validation AUC. At n≈550 this will probably overfit;
it becomes the right answer once you have a few thousand labeled episodes. Attempt it, but expect
rung 2 to win on this dataset and don't torture the hyperparameters to prove otherwise.

Whatever you ship, it's a **calibrated scorer**, not a hard classifier. Output a probability, save
`predict_proba`, and pick the threshold at deployment time (§7).

---

## 7. Evaluation

**Split by session, never by episode.** Episodes from the same session share a project, a task, and
a writing style; an episode-level split leaks and will inflate your numbers by 10–15 points. Use
`GroupShuffleSplit(groups=session_id)`. With 184 sessions, use 5-fold grouped CV rather than a
single split — a single 20% test split is 37 sessions and the variance is brutal.

**Metrics, in order of what actually matters:**

1. **Precision at a fixed retention rate.** You're building a filter. The real question is "if I
   keep the top 40% of episodes by score, what fraction are actually good?" Report P@30%, P@50%,
   P@70% retention. This is the number to optimize.
2. **ROC-AUC / PR-AUC** — threshold-free, good for comparing rungs.
3. **Calibration** — reliability curve + Brier score. If you plan to threshold by score, the scores
   need to mean something. Apply Platt scaling or isotonic regression on a held-out fold if not.
4. Accuracy/F1 last, and only at your chosen threshold.

**Report all of these twice:** once against the judge labels (5-fold CV) and once against your
150 human labels. The human number is the real one. The gap between them tells you how much of the
model's error is inherited from the judge.

**Baselines to beat.** A model that doesn't beat these is not doing anything:
- Always predict majority class.
- `n_tool_uses > 0 AND n_assistant_messages > 3`.
- Episode character count alone.

---

## 8. Integration with `tracer`

`tracer` is C; the model is Python. Don't fight that — keep them separate and join on IDs.

**Recommended: a scoring sidecar.**

```
tracer export -o traces/              # unchanged
python scripts/score.py traces/       # writes traces/scores.jsonl
python scripts/filter.py traces/ --min-score 0.6 -o traces-filtered/
```

`scores.jsonl`, one line per episode:

```json
{"session_id": "...", "episode": 3, "score": 0.82, "keep": true,
 "features": {"repeat_tool_rate": 0.0, "tool_error_rate": 0.11},
 "model_version": "quality-v1"}
```

This keeps the C binary's job (parse, redact, export — which it does well) separate from the ML
job, adds no dependencies to the build, and lets you re-score an existing export without re-reading
`~/.claude`.

If you later want scoring inside the binary: export the model to ONNX and link `onnxruntime`, or —
much simpler — if rung 1 wins, hand-transcribe the logistic regression coefficients into
`src/score.c`. A 20-feature linear model is 20 multiply-adds. Add `--min-score` to the CLI in
`src/main.c` alongside the existing `--clean` / `--exclude` flags at that point, not before.

---

## 9. Iteration loop

After v1 ships, the highest-value loop is **active learning on disagreement**:

1. Score all episodes.
2. Pull the 50 episodes closest to the decision boundary (`|score - 0.5|` smallest).
3. Human-label those 50.
4. Retrain.

Boundary examples are worth roughly 5× a random example at this sample size. Two rounds of this
will move the needle more than any architecture change.

Also worth doing: whenever you disagree with the model on a real filtering decision, write the
episode ID and the reason into `disagreements.jsonl`. That file becomes the next rubric revision.

---

## 10. Known risks

| Risk | Mitigation |
|---|---|
| **n is too small.** 550 judged episodes is thin. | Build the pipeline so re-running on a 10× export is one command. Prefer rung 1/2 models. Report confidence intervals, not point estimates. |
| **Single-user distribution.** These are all your traces, one identity token, 14 projects. The model learns *your* work, not "good traces." | Fine if the goal is filtering your own export. Say so explicitly. Don't ship it as a general-purpose classifier without re-validating on someone else's traces. |
| **Judge and model share blind spots.** Distillation inherits the teacher's errors. | The 150-episode human test set is the only defense. Don't skip it. |
| **Heuristic leakage.** (See §4a.) | Train on judge-labeled episodes only; apply heuristics as a prefilter. |
| **Class imbalance.** Expect ~30% positive. | `class_weight="balanced"`, and evaluate on PR-AUC rather than ROC-AUC, which flatters imbalanced problems. |
| **Redaction artifacts as features.** `standard` cleaning replaced 32,464 identity strings and 4,319 secrets. `[REDACTED]` density could become a spurious feature correlated with project rather than quality. | Check feature importance for redaction-derived signals; strip them if they rank high. |
| **Rubric drift.** Your notion of "good" will change as you look at data. | Version `rubric.md` in git. Re-judge from scratch when it changes materially — don't mix label generations. |

---

## 11. Build order

| # | Deliverable | Est. |
|---|---|---|
| 1 | `rubric.md` — the four axes, thresholds, 5 worked examples from real episodes | 1h |
| 2 | `scripts/episodes.py` — segment `sessions.jsonl` → `episodes.jsonl`; handle the §2 edge cases | 2h |
| 3 | `scripts/heuristics.py` — auto-label the obvious negatives; print the surviving count | 1h |
| 4 | `scripts/judge.py` — batch judge with cached rubric + structured output | 2h |
| 5 | Human audit of 150 stratified episodes; measure judge agreement; revise rubric and re-run #4 if <80% | 2h |
| 6 | `scripts/features.py` — structured features + episode serialization | 2h |
| 7 | `scripts/train.py` — rungs 1–3, grouped 5-fold CV, the metrics in §7 | 3h |
| 8 | `scripts/score.py` + `scripts/filter.py` — the sidecar in §8 | 2h |
| 9 | Active-learning round 1 (§9) | 2h |

Roughly two focused days to a working filter. Steps 1–5 are the ones that determine whether it
works; steps 6–8 are mechanical.

**Do step 5 before step 6.** The temptation is to skip the human audit and go straight to
modeling — that's how you end up with a model that scores 0.91 on labels that are 60% correct.
