"""Cross-check of the ESPHome component's program-image builder against a Python reference.

The C++ builder (esphome/components/tfled/tfled_image.cpp) is compiled natively and its output is
compared byte by byte with the reference implementation below, which uses the same font table
(esphome/components/tfled/tfled_font.h) and the same program layout as tfled/image.py.
"""

import re
import shutil
import struct
import subprocess
import sys
from pathlib import Path

import pytest

REPO = Path(__file__).resolve().parent.parent
COMPONENT = REPO / "esphome" / "components" / "tfled"
HARNESS = REPO / "tests" / "esphome_image_test.cpp"
PROTOCOL_HARNESS = REPO / "tests" / "tfled_protocol_test.cpp"

LIT = 0x32
PLANES = 3
PROGRAM_HDR = 0x1BC
FILE_HDR = 0x80
PROG_OFF = 0x84

ALIGNS = {"left": 0, "center": 1, "right": 2}


def parse_font():
    """The 8x8 glyph table of the component (one byte per row, bit 0 = leftmost pixel)."""
    text = (COMPONENT / "tfled_font.h").read_text()
    body = text.split("TFLED_FONT_8X8[95][8] = {", 1)[1]
    rows = re.findall(r"\{([^{}]*)\}", body)
    return [[int(x, 16) for x in re.findall(r"0x([0-9A-Fa-f]{2})", row)] for row in rows]


FONT = parse_font()


class Rng:
    """The generator the C++ side uses for the obfuscated file header."""

    def __init__(self, seed):
        self.state = seed or 1

    def next(self):
        self.state = (self.state * 1664525 + 1013904223) & 0xFFFFFFFF
        return self.state

    def below(self, n):
        return self.next() % n


def render_text(text, scale, color=(255, 0, 0)):
    """Text -> (width, height, pixels) with three bytes per pixel, cropped to the ink."""
    scale = max(1, scale)
    cell = 8 * scale
    width = len(text) * cell
    height = cell
    px = bytearray(width * height * 3)
    for i, ch in enumerate(text):
        code = ord(ch)
        if code < 0x20 or code > 0x7E:
            code = ord("?")
        glyph = FONT[code - 0x20]
        for gy in range(8):
            for gx in range(8):
                if not (glyph[gy] >> gx) & 1:
                    continue
                for sy in range(scale):
                    for sx in range(scale):
                        x = i * cell + gx * scale + sx
                        y = gy * scale + sy
                        off = (y * width + x) * 3
                        px[off:off + 3] = bytes(color)

    min_x, max_x, min_y, max_y = width, -1, height, -1
    for y in range(height):
        for x in range(width):
            off = (y * width + x) * 3
            if max(px[off], px[off + 1], px[off + 2]) > LIT:
                min_x, max_x = min(min_x, x), max(max_x, x)
                min_y, max_y = min(min_y, y), max(max_y, y)
    if max_x < 0:
        return 1, 1, bytearray(3)
    out_w = max_x - min_x + 1
    out_h = max_y - min_y + 1
    out = bytearray(out_w * out_h * 3)
    for y in range(out_h):
        for x in range(out_w):
            src = ((y + min_y) * width + (x + min_x)) * 3
            dst = (y * out_w + x) * 3
            out[dst:dst + 3] = px[src:src + 3]
    return out_w, out_h, out


def round32(w):
    return (w + 31) // 32 * 32


def pack_frame(rows, w):
    """rows: list of rows, each a list of (r, g, b) tuples."""
    w32 = round32(w)
    out = bytearray()
    # plane-major: all R rows, then all G rows, then all B rows
    for c in range(PLANES):
        for row in rows:
            for x0 in range(0, w32, 32):
                v = 0
                for i in range(32):
                    x = x0 + i
                    if x < w and row[x][c] > LIT:
                        v |= 1 << i
                out += struct.pack("<I", v)
    return bytes(out)


def build_pages(ink_w, ink_h, px, w, h, scrolling, align):
    off_y = (h - ink_h) // 2
    if scrolling:
        n = max(1, -(-ink_w // w))
        off_x = 0
    else:
        n = 1
        off_x = {"left": 0, "center": (w - ink_w) // 2, "right": w - ink_w}[align]
    frames = []
    for k in range(n):
        frame = [[(0, 0, 0)] * w for _ in range(h)]
        for y in range(ink_h):
            if not 0 <= y + off_y < h:
                continue
            for x in range(w):
                sx = x + k * w - off_x
                if 0 <= sx < ink_w:
                    off = (y * ink_w + sx) * 3
                    frame[y + off_y][x] = (px[off], px[off + 1], px[off + 2])
        frames.append(frame)
    return frames


def build_item(frames, w, effect, stay, speed):
    n = len(frames)
    if effect in (3, 5):
        delay = 0
    elif effect == 2:
        delay = 0xFFFF
    else:
        delay = stay
    eff_byte = effect - 1 if effect > 5 else effect
    hdr = struct.pack("<IHBBBBBBHH4x", 0, delay, min(n, 255), 1, 0, eff_byte, speed, 0, 0, w)
    order = list(range(n))
    if effect == 5:
        order.reverse()
    body = b"".join(struct.pack("<HBB", delay, 0, 0) + pack_frame(frames[i], w) for i in order)
    return hdr + body


def build_file_header(nprograms, seed):
    rng = Rng(seed)
    h = bytearray(0x80 | rng.below(128) for _ in range(FILE_HDR))
    h[0x46:0x4C] = bytes(6)
    r1 = rng.below(256)
    r2 = rng.below(256)
    struct.pack_into("<H", h, 0x78, nprograms)
    h[0x7A] = 0x50
    h[0x7B] = 55 + rng.below(50)
    h[0x7C] = r1
    h[0x7D] = (0x55 - r1 - nprograms) & 255
    h[0x7E] = r2
    h[0x7F] = (nprograms - r2) & 255
    return bytes(h)


def build_text_image(text, w, h, effect, align, speed, seed, scale=1):
    ink_w, ink_h, px = render_text(text, scale)
    frames = build_pages(ink_w, ink_h, px, w, h, effect in (3, 5), align)
    item = build_item(frames, w, effect, 100, speed)
    prog = bytearray(PROGRAM_HDR)
    struct.pack_into("<HBBIIII", prog, 0, 60, 0, 0xFF, 0, 0xFFFFFFFF, 0, 0xFFFFFFFF)
    struct.pack_into("<I", prog, 0x198, 0x00015A01)
    struct.pack_into("<IHHHH", prog, 0xD8, PROG_OFF + PROGRAM_HDR, 0, 0, w, h)
    return build_file_header(1, seed) + struct.pack("<I", PROG_OFF) + bytes(prog) + item


def compiler():
    for name in ("clang++", "g++"):
        path = shutil.which(name)
        if path:
            return path
    return None


@pytest.fixture(scope="module")
def native_builder(tmp_path_factory):
    """Compile the component's image builder and the test harness natively."""
    cxx = compiler()
    if cxx is None:
        pytest.skip("no C++ compiler found")
    out = tmp_path_factory.mktemp("tfled_native") / "tfled_image_test"
    cmd = [
        cxx,
        "-std=c++17",
        "-O1",
        "-I",
        str(COMPONENT),
        str(HARNESS),
        str(COMPONENT / "tfled_image.cpp"),
        "-o",
        str(out),
    ]
    result = subprocess.run(cmd, capture_output=True, text=True)
    if result.returncode != 0:
        pytest.fail(f"the native build failed:\n{result.stderr}")
    return out


@pytest.mark.parametrize(
    "text,scale,effect,align,speed",
    [
        ("HELLO", 1, 2, "center", 1),
        ("SALE 50%", 2, 2, "left", 1),
        ("OPEN", 3, 3, "center", 10),
        ("gjpqy", 2, 5, "right", 5),
        ("A", 1, 6, "left", 1),
    ],
)
def test_image_builder_matches_python(native_builder, tmp_path, text, scale, effect, align, speed):
    """The C++ builder and the Python reference must produce the same bytes."""
    w, h = 128, 32
    seed = 0x1234ABCD
    out = tmp_path / "image.bin"
    subprocess.run(
        [
            str(native_builder),
            str(out),
            str(w),
            str(h),
            str(scale),
            str(effect),
            str(ALIGNS[align]),
            str(speed),
            str(seed),
            text,
        ],
        check=True,
    )
    expected = build_text_image(text, w, h, effect, align, speed, seed, scale=scale)
    assert out.read_bytes() == expected


def test_font_table_is_complete():
    """The component needs a glyph for every printable ASCII character."""
    assert len(FONT) == 95
    assert all(len(glyph) == 8 for glyph in FONT)


# ---------- the protocol helpers (esphome/components/tfled/tfled_protocol.h) ----------


def build_reply(status, payload=b""):
    """A reply of the panel: [len16][0x0a][0][status][payload][counter][sum16]."""
    n = len(payload) + 12
    buf = bytearray(n)
    buf[0:2] = n.to_bytes(2, "little")
    buf[2] = 0x0A
    buf[3] = 0
    buf[4] = status
    buf[8 : 8 + len(payload)] = payload
    buf[n - 2 : n] = sum(buf[: n - 2]).to_bytes(2, "little")
    return bytes(buf)


@pytest.fixture(scope="module")
def native_protocol(tmp_path_factory):
    """Compile the protocol helpers of the component natively."""
    cxx = compiler()
    if cxx is None:
        pytest.skip("no C++ compiler found")
    out = tmp_path_factory.mktemp("tfled_protocol") / "tfled_protocol_test"
    cmd = [
        cxx,
        "-std=c++17",
        "-O1",
        "-I",
        str(COMPONENT),
        str(PROTOCOL_HARNESS),
        "-o",
        str(out),
    ]
    result = subprocess.run(cmd, capture_output=True, text=True)
    if result.returncode != 0:
        pytest.fail(f"the native build failed:\n{result.stderr}")
    return out


def run_protocol(binary, *args):
    result = subprocess.run(
        [str(binary), *[str(a) for a in args]], capture_output=True, text=True, check=True
    )
    return result.stdout.strip()


def test_protocol_frame_matches_python(native_protocol):
    """The C++ frame has to be the same as the one of tfled/protocol.py."""
    sys.path.insert(0, str(REPO))
    from tfled import protocol as p

    payload = bytes(range(16))
    for cmd, a1, a2, addr, counter, bl in (
        (0x12, 0, 0, 1, 6, 8),
        (0x14, 0, 0, 1, 7, 15),
        (0x13, 0, 0, 0x1234, 200, 11),
    ):
        got = run_protocol(
            native_protocol, "frame", cmd, a1, a2, addr, counter, bl, payload.hex()
        )
        assert got == p.frame(cmd, a1, a2, addr, payload, counter=counter, bl=bl).hex()


def test_protocol_reply_matches_python(native_protocol):
    """The C++ reply parser has to read what tfled/protocol.py reads."""
    sys.path.insert(0, str(REPO))
    from tfled import protocol as p

    payload = b"hello"
    reply = build_reply(0, payload)
    parsed = p.parse_reply(reply)
    assert parsed.status == 0 and parsed.payload == payload

    assert run_protocol(native_protocol, "reply", reply.hex()) == f"ok 0 {payload.hex()}"
    # a byte in front of the reply: the parser has to find the reply anyway
    assert (
        run_protocol(native_protocol, "reply", "a5" + reply.hex())
        == f"ok 0 {payload.hex()}"
    )
    # a broken reply is not accepted
    assert run_protocol(native_protocol, "reply", "a5" + reply[:-2].hex() + "ffff") == "invalid"
    # a header that looks right but is not complete must not hide the reply behind it
    fake = "40000a00"  # length 64, 0x0a, 0 - but the frame is not there
    assert run_protocol(native_protocol, "reply", fake + reply.hex()) == f"ok 0 {payload.hex()}"


# ---------- the memory of the image builder ----------


@pytest.fixture(scope="module")
def native_asan(tmp_path_factory):
    """Compile the image builder with the address sanitizer."""
    cxx = compiler()
    if cxx is None:
        pytest.skip("no C++ compiler found")
    out = tmp_path_factory.mktemp("tfled_asan") / "tfled_image_test"
    cmd = [
        cxx,
        "-std=c++17",
        "-O1",
        "-g",
        "-fsanitize=address",
        "-I",
        str(COMPONENT),
        str(HARNESS),
        str(COMPONENT / "tfled_image.cpp"),
        "-o",
        str(out),
    ]
    result = subprocess.run(cmd, capture_output=True, text=True)
    if result.returncode != 0:
        pytest.fail(f"the native build failed:\n{result.stderr}")
    return out


@pytest.mark.parametrize(
    "text,scale",
    [
        ("A" * 255, 0),
        ("A" * 255, 1),
        ("A" * 255, 4),
        ("A" * 4096, 2),
        ("", 1),
    ],
)
def test_image_builder_is_memory_safe(native_asan, tmp_path, text, scale):
    """A long text must not write past the buffer (the width of the text used to wrap)."""
    out = tmp_path / "image.bin"
    result = subprocess.run(
        [
            str(native_asan),
            str(out),
            "128",
            "32",
            str(scale),
            "2",
            "1",
            "10",
            "0x1234",
            text,
        ],
        capture_output=True,
        text=True,
    )
    assert result.returncode == 0, result.stderr
    assert "AddressSanitizer" not in result.stderr
