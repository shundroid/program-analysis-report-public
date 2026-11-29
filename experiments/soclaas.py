"""Enumerate indirect call targets via SoCLaaS."""
import json
import os
from pathlib import Path
import re
import shlex
import time
import urllib.error
import urllib.request

ENDPOINT = "https://soclaas-api.comp.nus.edu.sg/v1/chat/completions"
MODEL = "qwen3.8:27b"


def api_key():
    if key := os.environ.get("SOCLAAS_API_KEY"):
        return key
    dot_env = Path(__file__).resolve().parents[1] / ".env"
    values = []
    if dot_env.is_file():
        for line in dot_env.read_text(encoding="utf-8-sig").splitlines():
            if match := re.fullmatch(r"\s*(?:export\s+)?SOCLAAS_API_KEY\s*=\s*(.*)", line):
                try:
                    values.extend(shlex.split(match[1], comments=True))
                except ValueError:
                    raise SystemExit("Invalid SOCLAAS_API_KEY quoting.") from None
    if len(values) != 1 or not values[0]:
        raise SystemExit("Set SOCLAAS_API_KEY in the environment or in the project .env file.")
    return values[0]


class NoRedirect(urllib.request.HTTPRedirectHandler):
    def redirect_request(self, req, fp, code, msg, headers, newurl):
        return None


def request(code):
    prompt = (
        "Analyze the indirect call identified by the CHECK THIS INDIRECT CALL BELOW comment. "
        "Consider all executions of the analyzed build reaching that call. "
        "Track assignments, data flow, and conditions affecting which function pointer reaches it. "
        "The input is a source excerpt with selected statements and initializer fields. "
        "Unshown fields may have explicit initializers in the original code. "
        "At the specified call, ... stands for omitted arguments. "
        "List the functions defined in the build that can be called there. "
        "Include a target only when the supplied code supports a path to that function "
        "at the specified call. "
        "Do not include a target solely because a hypothetical caller or assignment "
        "absent from the supplied code could make it possible. "
        "State any missing evidence in your explanation. "
        'Return only a JSON object in this order: first "reason", a string explaining your '
        'evidence and any uncertainty in at most three short sentences (70 words total), '
        'then "targets", an array of function names.'
    )
    return {
        "model": MODEL, "messages": [{"role": "user", "content": f"{prompt}\n\n{code}"}],
        "temperature": 0, "reasoning_effort": "none", "max_tokens": 512,
    }


def parse(response):
    choice = response["choices"][0]
    if choice["finish_reason"] != "stop":
        raise ValueError("Incomplete model output")
    content = choice["message"]["content"].strip()
    fenced = re.fullmatch(r"```(?:json)?\s*(.*?)\s*```", content, re.DOTALL)
    if fenced:
        content = fenced[1]
    result = json.loads(content)
    if not isinstance(result, dict) or tuple(result) != ("reason", "targets"):
        raise ValueError('Expected a JSON object with "reason" followed by "targets"')
    reason = result["reason"]
    if not isinstance(reason, str) or not reason.strip():
        raise ValueError("Expected a nonempty reason string")
    values = result["targets"]
    if not isinstance(values, list) or any(not isinstance(name, str) or
            re.fullmatch(r"[A-Za-z_][A-Za-z_0-9]*", name) is None for name in values):
        raise ValueError("Expected an array of C function names")
    names = set(values)
    if len(names) != len(values):
        raise ValueError("Duplicate name in model output")
    return {"reason": reason, "targets": sorted(names)}


def complete(key, payload, response_path, *, timeout=85):
    message = urllib.request.Request(
        ENDPOINT, json.dumps(payload).encode("utf-8"),
        {"Authorization": f"Bearer {key}", "Content-Type": "application/json"},
    )
    start = time.perf_counter()
    result = {}
    try:
        with urllib.request.build_opener(NoRedirect()).open(message, timeout=timeout) as response:
            raw = response.read().decode("utf-8").replace(key, "[redacted]")
    except urllib.error.HTTPError as error:
        detail = error.read().decode("utf-8", errors="replace").replace(key, "[redacted]")
        out_of_context = error.code == 400 and "context" in detail.lower()
        result.update(status="context_limit" if out_of_context else "api_error",
                      http_status=error.code, error=detail[:1000])
    except (urllib.error.URLError, TimeoutError) as error:
        result.update(status="api_error", error=str(error).replace(key, "[redacted]"))
    else:
        response_path.write_text(raw)
        try:
            response = json.loads(raw)
            result["usage"] = response.get("usage")
            result.update(status="answered", **parse(response))
        except (ValueError, KeyError, TypeError, IndexError, AttributeError) as error:
            result.update(status="invalid_answer", error=str(error))
    result["seconds"] = round(time.perf_counter() - start, 3)
    result["transport"] = "direct_https"
    return result
