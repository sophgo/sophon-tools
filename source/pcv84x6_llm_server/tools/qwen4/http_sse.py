"""Isolated loopback SSE benchmark. See tools.cv84x6_sse for the shared protocol."""

from tools.cv84x6_sse import main as benchmark
from tools.qwen4.bench import ion

MODEL = "local-q4-test"


def main():
    benchmark(MODEL, ion)


if __name__ == "__main__":
    main()
