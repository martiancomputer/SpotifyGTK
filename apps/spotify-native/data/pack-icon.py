"""Pack the desktop PNGs as a Windows icon without re-encoding them."""

from pathlib import Path
import struct
import sys

images = [Path(name).read_bytes() for name in sys.argv[2:]]
offset = 6 + 16 * len(images)
with Path(sys.argv[1]).open("wb") as output:
    output.write(struct.pack("<HHH", 0, 1, len(images)))
    for image in images:
        width, height = struct.unpack_from(">II", image, 16)
        if width != height or not 1 <= width <= 256:
            raise ValueError("Expected square icons up to 256 pixels")
        # In an ICO directory a zero dimension denotes 256 pixels.
        size = width % 256
        output.write(struct.pack("<BBBBHHII", size, size, 0, 0, 1, 32, len(image), offset))
        offset += len(image)
    output.writelines(images)
