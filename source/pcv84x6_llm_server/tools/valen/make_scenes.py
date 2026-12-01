"""Generate the deterministic synthetic scenes used by the port's image cases.

Two scenes: a table with a red mug at a known rectangle, and a red box on a
shelf. The drawn rectangles are the ground truth for the bbox IoU check, so the
generator returns them alongside the image.
"""

import json
import os
import sys

from PIL import Image, ImageDraw


def draw_scene(path, box, label):
    """640x480 room-ish background with one saturated red object at `box`."""
    width, height = 768, 768
    image = Image.new("RGB", (width, height), (232, 226, 214))
    draw = ImageDraw.Draw(image)

    # Table surface and a horizon, so the scene has structure beyond the object.
    draw.rectangle([0, 480, width, height], fill=(150, 110, 70))
    draw.rectangle([0, 474, width, 482], fill=(120, 86, 52))
    # Two blue books, deliberately not red, to test that colour is respected.
    draw.rectangle([96, 400, 320, 474], fill=(40, 70, 170))
    draw.rectangle([112, 342, 304, 400], fill=(30, 55, 140))

    x1, y1, x2, y2 = box
    draw.rectangle([x1, y1, x2, y2], fill=(196, 30, 30))
    # A handle, so it reads as a mug rather than a bare rectangle.
    r = (y2 - y1) // 4
    draw.ellipse([x2 - r // 2, y1 + r, x2 + r + r // 2, y2 - r], outline=(196, 30, 30), width=6)
    draw.ellipse([x1 + 8, y1 + 8, x2 - 20, y1 + 40], fill=(224, 90, 90))

    os.makedirs(os.path.dirname(path), exist_ok=True)
    image.save(path, format="PNG")
    return {
        "path": path,
        "width": width,
        "height": height,
        "label": label,
        # Normalized [x1, y1, x2, y2] as the Decisions contract expects.
        "bbox": [x1 / width, y1 / height, x2 / width, y2 / height],
    }


def main():
    out = sys.argv[1] if len(sys.argv) > 1 else "assets"
    scenes = {
        "scene": draw_scene(os.path.join(out, "scene.png"), (432, 336, 564, 480), "The red mug."),
        "shelf": draw_scene(os.path.join(out, "shelf.png"), (180, 120, 260, 190), "The red box."),
    }
    json.dump(scenes, open(os.path.join(out, "scenes.json"), "w"), indent=1)
    print(json.dumps(scenes, indent=1))


if __name__ == "__main__":
    main()
