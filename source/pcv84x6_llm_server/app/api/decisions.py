"""The Decisions contract: validate a public Valen request, and its media.

Valen's public body is ``{input, questions}`` plus an optional ``temperature``
and ``model``. ``input`` is either a string or an OpenAI-style message list;
``questions`` is 1–256 typed questions, each ``predicate`` / ``choice`` /
``score`` / ``bbox``.

The validation here is a faithful copy of ``valen_sdk.protocol.to_internal``
(0.5.1), which is the contract the vendor publishes and the one MYS-3180's
board acceptance used. Why a copy rather than a dependency: ``valen-sdk`` needs
torch for its local backend and is not on the board, and this module has to run
in the *API* process -- which has no NPU library at all -- to reject a bad
request before a worker is asked to answer it.

What is *not* copied is anything that computes: the prompt compiler, the mask
and the heads stay in ``tools/valen`` and run in the worker, where the model is.
This file only decides whether a request is answerable, and pulls the images
out of it.

``temperature`` is validated here and **applied by the executor**, exactly as
``valen_sdk.responses.answer`` applies it: ``softmax(logits / T)`` over each
question's candidates. The default 1.0 is a no-op, which is why the accepted
board cross-check -- which sends no temperature -- is unchanged. ``bbox``
questions have no candidates and ignore it.
"""

from __future__ import annotations

import base64
import binascii
import copy
import math
import re
from typing import Any

#: The largest image one request may carry, matching the official SDK's own
#: cap on an inline ``data:`` image (``protocol.local_images``: 24 MiB encoded).
MAX_IMAGE_BYTES = 24 * 1024 * 1024

#: The whole request's media budget. A decision request holds every image in
#: this process and then in the worker, and the board has 2.6 GB of RAM; four
#: images at the per-image cap is already more than a sensible prompt.
MAX_TOTAL_IMAGE_BYTES = 48 * 1024 * 1024

#: OpenAI's message roles, which is what the official validator accepts.
ROLES = ("user", "assistant", "system")

QUESTION_TYPES = ("predicate", "choice", "score", "bbox")

_DATA_IMAGE = re.compile(r"^data:(?P<mime>image/[^;,]+)?;base64,(?P<data>.*)$",
                         re.DOTALL)


class DecisionsRequestError(ValueError):
    """The body is not a request this port can answer; the message says why."""


def validate(body: Any) -> dict:
    """The part of ``protocol.to_internal`` the port needs, or a 400.

    Returns a normalised copy with each question's type mapped to its internal
    name (``predicate`` -> ``noul``, as the prompt spells it) and its candidates
    resolved, which is what the executor's compiler expects. Illegal media is
    rejected here as well, so nothing downstream has to wonder whether a
    ``video_url`` part is possible.
    """
    if not isinstance(body, dict):
        raise DecisionsRequestError("Request must be an object")

    temperature = body.get("temperature", 1.0)
    if (isinstance(temperature, bool) or not isinstance(temperature, (int, float))
            or not math.isfinite(temperature) or temperature <= 0):
        raise DecisionsRequestError("temperature must be finite and positive")

    source = body.get("input")
    if isinstance(source, str):
        pass
    elif isinstance(source, list) and source:
        # Copied before rewriting: the caller's body is also what the inference
        # record stores, and a record that says `image_url` for a request the
        # client wrote as `input_image` is a small lie in the one place an
        # operator goes to compare what was sent with what came back.
        source = copy.deepcopy(source)
        for message in source:
            if not isinstance(message, dict) or message.get("role") not in ROLES:
                raise DecisionsRequestError(
                    "input messages require a supported role (user / assistant / system)")
            content = message.get("content")
            if isinstance(content, str):
                continue
            if not isinstance(content, list) or not content:
                raise DecisionsRequestError(
                    "message content must be text or a nonempty list")
            for part in content:
                if not isinstance(part, dict):
                    raise DecisionsRequestError("content parts must be objects")
                kind = part.get("type")
                if kind in ("input_text", "text"):
                    if not isinstance(part.get("text"), str):
                        raise DecisionsRequestError("text parts need a string `text`")
                elif kind in ("input_image", "image_url"):
                    # Two spellings of the same thing: the official request uses
                    # `input_image` with a bare URL string and rewrites it to
                    # `image_url: {url}`, which is OpenAI's. Accept both, and
                    # normalise to OpenAI's so there is one shape below.
                    url = part.get("image_url")
                    if isinstance(url, dict):
                        url = url.get("url")
                    if not isinstance(url, str) or not url:
                        raise DecisionsRequestError(
                            "image parts need an `image_url` string (a data: URL "
                            "or a path inside the model's media root)")
                    part["type"] = "image_url"
                    part["image_url"] = {"url": url}
                elif kind in ("input_video", "video_url"):
                    raise DecisionsRequestError(
                        "video is not supported by this port; send an image or text")
                else:
                    raise DecisionsRequestError(
                        "Use input_text or input_image content parts")
    else:
        raise DecisionsRequestError("input must be text or a nonempty message list")

    public = body.get("questions")
    if not isinstance(public, list) or not 1 <= len(public) <= 256:
        raise DecisionsRequestError("questions must contain 1–256 questions")

    seen: set[str] = set()
    questions = []
    for index, question in enumerate(public):
        if not isinstance(question, dict):
            raise DecisionsRequestError("questions must be objects")
        name = question.get("name", str(index))
        if not isinstance(name, str) or not name:
            raise DecisionsRequestError("question names must be unique nonempty strings")
        if name in seen:
            raise DecisionsRequestError(f"duplicate question name {name!r}")
        seen.add(name)
        kind = question.get("type")
        instructions = question.get("instructions")
        if not isinstance(instructions, str) or not instructions.strip():
            raise DecisionsRequestError(
                f"{name}: instructions must be nonempty text")
        if kind not in QUESTION_TYPES:
            raise DecisionsRequestError(
                f"{name}: question type must be predicate, choice, score or bbox")
        entry: dict[str, Any] = {"name": name, "type": kind,
                                 "instructions": instructions}
        if kind in ("choice", "score"):
            field = "choices" if kind == "choice" else "levels"
            entries = question.get(field)
            minimum = 1 if kind == "choice" else 2
            if not isinstance(entries, list) or not minimum <= len(entries) <= 255:
                raise DecisionsRequestError(
                    f"{name}: {kind} requires {minimum}–255 candidates in `{field}`")
            labels, descriptions = [], []
            for candidate in entries:
                if not isinstance(candidate, dict):
                    raise DecisionsRequestError(f"{name}: candidates must be objects")
                label = candidate.get("value" if kind == "choice" else "label")
                if kind == "choice" and not isinstance(label, (str, bool)):
                    raise DecisionsRequestError(
                        f"{name}: choice values must be strings or booleans")
                if kind == "score" and not isinstance(label, str):
                    raise DecisionsRequestError(
                        f"{name}: level labels must be strings")
                if label in labels:
                    raise DecisionsRequestError(
                        f"{name}: candidate values/labels must be unique")
                description = candidate.get("description")
                if not isinstance(description, str) or not description.strip():
                    raise DecisionsRequestError(
                        f"{name}: candidate descriptions must be nonempty text")
                labels.append(label)
                descriptions.append(description)
            entry[field] = [dict(candidate) for candidate in entries]
            entry["labels"] = labels
            entry["descriptions"] = descriptions
        elif kind == "bbox":
            image = question.get("image", 0)
            if type(image) is not int or image < 0:
                raise DecisionsRequestError(
                    f"{name}: bbox image must be a nonnegative image index")
            entry["image"] = image
        questions.append(entry)

    return {"input": source, "questions": questions,
            # Carried through because the executor applies it: the official
            # implementation calibrates the candidate logits with it
            # (valen_sdk.responses.answer), and a caller that asks for a sharper
            # distribution must get the same numbers the reference would.
            "temperature": float(temperature),
            **({"model": body["model"]} if "model" in body else {})}


def image_parts(request: dict) -> list[dict]:
    """Every image part of a request, in the order the prompt lays them out.

    One definition, used both here (to decode the bytes) and in the worker (to
    splice them back on), so the two cannot pair the wrong blob with the wrong
    question. Text-only requests return an empty list.
    """
    source = request.get("input")
    if isinstance(source, str):
        return []
    out = []
    for message in source or ():
        content = message.get("content")
        if not isinstance(content, list):
            continue
        for part in content:
            if part.get("type") in ("input_image", "image_url"):
                out.append(part)
    return out


def decode_media(request: dict) -> list[bytes]:
    """The bytes of each image the request names, in order.

    Only inline ``data:`` images and paths are accepted. A remote URL is
    refused rather than fetched: this board is offline by design, and a request
    that made the *service* issue an HTTP call would be an SSRF surface for a
    caller who only has an inference key.
    """
    blobs: list[bytes] = []
    total = 0
    for index, part in enumerate(image_parts(request)):
        url = part.get("image_url")
        if isinstance(url, dict):
            url = url.get("url")
        if not isinstance(url, str) or not url:
            raise DecisionsRequestError("image parts need an `image_url` string")
        if url.startswith("data:"):
            match = _DATA_IMAGE.match(url)
            if not match:
                raise DecisionsRequestError(
                    "inline images must be a data:image/...;base64,... URL")
            try:
                blob = base64.b64decode(match.group("data"), validate=True)
            except (ValueError, binascii.Error) as exc:
                raise DecisionsRequestError(f"image {index} is not valid base64: {exc}")
        elif "://" in url:
            raise DecisionsRequestError(
                f"remote media is not supported: {url}. Send the image inline as "
                "a data URL")
        else:
            raise DecisionsRequestError(
                f"image {index} names a path ({url}); the API accepts inline "
                "data: URLs only")
        if not blob:
            raise DecisionsRequestError(f"image {index} decoded to zero bytes")
        if len(blob) > MAX_IMAGE_BYTES:
            raise DecisionsRequestError(
                f"image {index} is {len(blob) / 2**20:.1f} MiB, over the "
                f"{MAX_IMAGE_BYTES // 2**20} MiB limit")
        total += len(blob)
        if total > MAX_TOTAL_IMAGE_BYTES:
            raise DecisionsRequestError(
                f"the request's images total more than "
                f"{MAX_TOTAL_IMAGE_BYTES // 2**20} MiB")
        blobs.append(blob)
    return blobs


def attach_images(request: dict, blobs: list[bytes]) -> None:
    """Splice decoded image bytes onto the request's image parts, in order.

    The worker calls this with the bytes the API sent, so both sides walk the
    request the same way and a two-image request cannot cross its media. A count
    mismatch is a request error rather than a guess: pairing image 2's bytes
    with question 1 would answer a different question than the caller asked.
    """
    parts = image_parts(request)
    if len(parts) != len(blobs):
        raise DecisionsRequestError(
            f"request carries {len(parts)} image(s) but {len(blobs)} were sent")
    for part, blob in zip(parts, blobs):
        part["_image_bytes"] = blob
