"""Confronto locale Ollama. Simula la scelta delle skill senza eseguirle."""

import argparse
import json
import statistics
import time
from urllib.request import Request, urlopen


TOOLS = [
    {"type": "function", "function": {"name": "get_current_datetime",
     "description": "Legge data e ora correnti.",
     "parameters": {"type": "object", "properties": {}}}},
    {"type": "function", "function": {"name": "get_weather",
     "description": "Legge il meteo per una città.",
     "parameters": {"type": "object", "properties": {"city": {"type": "string"}},
                    "required": ["city"]}}},
    {"type": "function", "function": {"name": "set_timer",
     "description": "Imposta un timer in secondi.",
     "parameters": {"type": "object", "properties": {"seconds": {"type": "integer"}},
                    "required": ["seconds"]}}},
]
CASES = [
    ("Che ore sono?", "get_current_datetime", {}),
    ("Che tempo fa a Roma?", "get_weather", {"city": "Roma"}),
    ("Imposta un timer di 120 secondi.", "set_timer", {"seconds": 120}),
    ("Ciao Monty!", None, {}),
]
JSON_SYSTEM = (
    'Sei Monty. Rispondi solo in JSON con commands, speech ed emotion. '
    'Per una skill usa {"cmd":"use_skill","params":{"skill":"nome", "...":"..."}} '
    'dentro commands. Per una conversazione usa commands vuoto. '
    'Skill disponibili get_current_datetime senza parametri, get_weather con city (stringa), '
    'set_timer con seconds (intero).'
)


def request_json(url, payload):
    request = Request(url, json.dumps(payload).encode(), {"Content-Type": "application/json"})
    with urlopen(request, timeout=600) as response:
        return json.load(response)


def run_case(args, threads, mode, case):
    prompt, expected, expected_args = case
    system = JSON_SYSTEM if mode == "json" else "Sei Monty. Usa gli strumenti quando servono. Rispondi in italiano."
    options = {"num_ctx": args.context, "num_thread": threads,
               "num_predict": args.max_tokens, "temperature": 0.1}
    payload = {"model": args.model, "stream": False, "think": False,
               "messages": [{"role": "system", "content": system},
                            {"role": "user", "content": prompt}], "options": options}
    if mode == "native":
        payload["tools"] = TOOLS
    start = time.perf_counter()
    response = request_json(args.host.rstrip("/") + "/api/chat", payload)
    elapsed = time.perf_counter() - start
    message = response.get("message", {})
    calls = []
    try:
        if mode == "native":
            calls = [(c["function"]["name"], c["function"].get("arguments", {}))
                     for c in message.get("tool_calls", [])]
        else:
            content = message.get("content", "").strip()
            if content.startswith("```"):
                content = content.split("```")[1].removeprefix("json").strip()
            data = json.loads(content)
            for command in data.get("commands", []):
                if command.get("cmd") == "use_skill":
                    params = dict(command.get("params", {}))
                    calls.append((params.pop("skill", None), params))
        if expected is None:
            correct = not calls and bool(message.get("content", "").strip())
        else:
            correct = len(calls) == 1 and calls[0][0] == expected and all(
                str(calls[0][1].get(k, "")).casefold() == str(v).casefold()
                for k, v in expected_args.items())
    except (ValueError, KeyError, TypeError, AttributeError):
        correct = False
    duration = response.get("eval_duration", 0) / 1e9
    result = {"seconds": round(elapsed, 2), "tok_s": round(response.get("eval_count", 0) / duration, 2) if duration else 0,
              "prompt_tokens": response.get("prompt_eval_count"), "correct": correct, "calls": calls}
    if not correct:
        result["content"] = message.get("content", "")[:800]
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--model", default="gemma4:e4b")
    parser.add_argument("--host", default="http://127.0.0.1:11434")
    parser.add_argument("--threads", type=int, nargs="+", default=[6, 12])
    parser.add_argument("--context", type=int, default=4096)
    parser.add_argument("--max-tokens", type=int, default=160)
    parser.add_argument("--repeats", type=int, default=1)
    args = parser.parse_args()
    if min(*args.threads, args.context, args.max_tokens, args.repeats) < 1:
        parser.error("I valori numerici devono essere positivi")
    for threads in args.threads:
        for mode in ("json", "native"):
            results = []
            for _ in range(args.repeats):
                for case in CASES:
                    result = run_case(args, threads, mode, case)
                    results.append(result)
                    print(json.dumps({"threads": threads, "mode": mode, "case": case[0], **result}, ensure_ascii=False), flush=True)
            print(json.dumps({"threads": threads, "mode": mode, "correct": sum(r["correct"] for r in results),
                              "total": len(results), "median_seconds": statistics.median(r["seconds"] for r in results)}, ensure_ascii=False), flush=True)


if __name__ == "__main__":
    main()
