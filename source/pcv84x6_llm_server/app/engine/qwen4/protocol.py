"""Render trusted protocol segments separately from user text and image payloads."""
from .encoding import Qwen4ChatEncoder
from ...api.tool_calls import flatten_content


def render_chat(messages, thinking, tools):
    prepared = []
    images = []
    for msg in messages:
        item = msg.model_dump(exclude_none=True)
        if isinstance(msg.content, list):
            parts = []
            for part in msg.content:
                text, blobs = flatten_content([part])
                if blobs:
                    images.extend(blobs)
                    parts.append({"type": "image"})
                else:
                    parts.append({"type": "text", "text": text})
            item["content"] = parts
        prepared.append(item)
    segments = Qwen4ChatEncoder(None).encode(prepared, tools=tools, enable_thinking=thinking,
                                             add_generation_prompt=True)
    return [[s.text, s.allow_special] for s in segments], images
