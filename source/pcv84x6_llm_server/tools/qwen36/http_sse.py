"""Isolated loopback SSE benchmark. See tools.cv84x6_sse for the shared protocol."""

from tools.cv84x6_sse import main as benchmark
from tools.qwen36.bench import ion

MODEL = "local-q36-test"


def main():
    benchmark(MODEL, ion, mem_limit_mb=25200)


if __name__ == "__main__":
    main()
