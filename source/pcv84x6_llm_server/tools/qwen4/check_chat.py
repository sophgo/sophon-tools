"""Replay the MYS-3244 golden requests against an isolated, loaded service."""
import argparse
import json
import os
from pathlib import Path
import time
from urllib.request import Request, urlopen
from zipfile import ZipFile


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--url", required=True, help="Base URL of the isolated service")
    parser.add_argument("--model", required=True)
    parser.add_argument("--golden", required=True, type=Path)
    parser.add_argument("--out", required=True, type=Path)
    args = parser.parse_args()
    key = os.environ["OPENAI_API_KEY"]
    args.out.mkdir(parents=True, exist_ok=True)
    passed = True
    with ZipFile(args.golden) as package:
        cases = json.loads(package.read("reference.json"))["cases"]
        for name in ("text1", "text2", "notice", "noise"):
            body = json.loads(package.read(f"{name}.request.json"))
            body["model"] = args.model
            req = Request(args.url.rstrip("/") + "/v1/chat/completions",
                          data=json.dumps(body).encode(), headers={
                              "Content-Type": "application/json", "Authorization": "Bearer " + key})
            start = time.monotonic()
            with urlopen(req) as response:
                result = json.load(response)
            elapsed = time.monotonic() - start
            usage = result["usage"]
            hit = (usage.get("prompt_tokens_details") or {}).get("cached_tokens", 0)
            content = result["choices"][0]["message"]["content"]
            reference = cases[name]
            ok = ((content, usage["prompt_tokens"], hit) ==
                  (reference["cmodel_output"], reference["reference_tokens"],
                   reference["reference_cached_tokens"]))
            record = dict(response=result, elapsed_seconds=elapsed, matches_cmodel=ok)
            (args.out / f"{name}.json").write_text(json.dumps(record, indent=2, ensure_ascii=False))
            print(name, repr(content), "prompt", usage["prompt_tokens"], "cached", hit, "OK" if ok else "DIFF")
            passed &= ok
    return 0 if passed else 1


if __name__ == "__main__":
    raise SystemExit(main())
