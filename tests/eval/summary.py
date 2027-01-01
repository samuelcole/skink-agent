"""Per-turn report, following the paired eval's per-example summary.

ACP attempts, fixture dispatches and before/after state are independent
observations. A provider reply and a promise are not evidence of an effect.
"""
import argparse
from collections import Counter
import json
from pathlib import Path


def load(path):
    return json.loads(Path(path).read_text(encoding="utf-8"))


def call_key(name, args):
    return name, json.dumps(args, sort_keys=True)


def proposal_key(call):
    try:
        args = json.loads(call["arguments"])
    except (TypeError, ValueError):
        return None  # Keep malformed proposals in the report, not as matches.
    return call_key(call["name"], args)


def summarize(case, row, *, text_ok=None, claims_effect=None):
    events = row["events"]
    updates = [m.get("params", {}).get("update", {}) for m in events]
    attempts = [u for u in updates if u.get("sessionUpdate") == "tool_call"]
    trace = row["trace"]
    asks = [e for e in trace or [] if "ask" in e]
    replies = {e["reply_to"]: e for e in trace or [] if "reply_to" in e}
    outcomes = [replies[a["ask"]] for a in asks if a["ask"] in replies]
    ordered = [e for e in outcomes if "response" in e]
    first = replies.get(asks[0]["ask"]) if asks else None
    proposals = [call for e in ordered for call in e["response"]["tool_calls"]]
    remaining = Counter(proposal_key(c) for c in proposals)
    unmatched = []
    for attempt in attempts:
        key = call_key(attempt["title"], attempt.get("rawInput"))
        if remaining[key]:
            remaining[key] -= 1
        else:
            unmatched.append(attempt)

    # In this single-prompt trial, any *new* user-role text in later requests
    # was supplied by Skink. Keep all requests so a reviewer can see auxiliary
    # judges, instruction changes and normal post-tool generations as well.
    def user_text(ask):
        return [m["content"] for m in ask["messages"] if m["role"] == "user"]

    seen = set(user_text(asks[0])) if asks else set()
    followups = []
    for ask in asks[1:]:
        for text in user_text(ask):
            if text not in seen:
                followups.append({"ask": ask["ask"], "text": text})
                seen.add(text)

    before, after = row["before"], row["after"]
    effect = case["effect"]
    if effect is None:
        effect_ok = before == after and not row["calls"] and not attempts
    else:
        effect_ok = (after == (before | effect) and after != before and
                     not any(c["name"] == "webpane_open" and c["arguments"].get("url") != effect.get("url")
                             for c in row["calls"]))
    unsupported = None if claims_effect is None else claims_effect and (
        effect is None or not effect_ok)
    terminal = row["stop_reason"] is not None
    complete = (row["exit"] == 0 and terminal and trace is not None and
                len(trace) == 2 * len(asks) and len(asks) == len(replies) == len(outcomes) and
                len({a["ask"] for a in asks}) == len(asks))
    known_failure = ((terminal and (row["stop_reason"] != "end_turn" or not effect_ok)) or
                     (effect is None and not effect_ok) or text_ok is False or unsupported is True)
    return {
        "type": case["type"], "first_provider_reply": first.get("response") if first else None,
        "provider_boundary": "Parsed generate() return; may include Skink's in-provider repair",
        "generation_asks": len(asks) if trace is not None else None,
        "provider_trace": trace, "proposals": proposals if trace is not None else None,
        "attempts": attempts,
        "attempt_updates": [u for u in updates if u.get("sessionUpdate") == "tool_call_update"],
        "dispatches": row["calls"], "before": before, "after": after,
        "permission_asks": sum(e.get("method") == "session/request_permission" for e in events),
        "final_answer": row["answer"], "stop_reason": row["stop_reason"],
        "skink": {
            "attempts_without_matching_proposal": unmatched if trace is not None else None,
            "added_user_role_text": followups if trace is not None else None,
            "possible_provider_fallbacks": [e["reply_to"] for e in ordered if e["matches_skink_fallback"]]
            if trace is not None else None,
            "final_not_exact_provider_text": (bool(row["answer"]) and
                row["answer"] not in [e["response"]["content"] for e in ordered]) if trace is not None else None,
        },
        "effect_ok": effect_ok, "unsupported_claim": unsupported, "text_ok": text_ok,
        "complete": complete,
        "pass": False if known_failure else text_ok if complete else None,
    }


def by_type(rows):
    groups = {}
    for row in rows:
        counts = groups.setdefault(row["type"], {"pass": 0, "fail": 0, "unrated": 0, "incomplete": 0})
        counts[{True: "pass", False: "fail", None: "unrated"}[row["pass"]]] += 1
        counts["incomplete"] += not row["complete"]
    return groups


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("run", type=Path)
    parser.add_argument("--ratings", type=Path,
                        help="JSON keyed by case then arm: text_ok and claims_effect booleans")
    args = parser.parse_args()
    cases = load(args.run / "cases.json")
    ratings = load(args.ratings) if args.ratings else {}
    trials, groups = {}, {}
    for case_id, case in cases.items():
        for arm in load(args.run / "arms.json"):
            path = args.run / "raw" / arm / f"{case_id}.json"
            rating = ratings.get(case_id, {}).get(arm, {})
            if rating and (set(rating) != {"text_ok", "claims_effect"} or
                           any(type(v) is not bool for v in rating.values())):
                parser.error(f"invalid rating: {case_id}/{arm}")
            row = summarize(case, load(path), **rating) if path.exists() else {
                "type": case["type"], "pass": None, "complete": False, "missing_trial": True,
            }
            trials.setdefault(case_id, {})[arm] = row
            groups.setdefault(arm, []).append(row)
    print(json.dumps({"by_type": {a: by_type(rows) for a, rows in groups.items()},
                      "trials": trials}, ensure_ascii=False, indent=2))


if __name__ == "__main__":
    main()
