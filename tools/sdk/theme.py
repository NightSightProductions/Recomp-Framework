"""The SDK's terminal look, after nightsightproductions.com: purple on near-black, uppercase labels, white tags.

Colour is 24-bit ANSI and only used on a terminal; NO_COLOR (no-color.org) or a pipe gives plain text.
"""
import os
import sys

# the site's palette (its :root variables)
PRIMARY = (0x8A, 0x2B, 0xE2)
ACCENT = (0xBA, 0x55, 0xD3)
DEEP_PURPLE = (0x3B, 0x1D, 0x66)
TEXT = (0xEC, 0xEC, 0xF0)
MUTED = (0xA4, 0xA4, 0xAD)
TAG_TEXT = (0x11, 0x11, 0x11)
TAG_BACKGROUND = (0xFF, 0xFF, 0xFF)
FAILURE = (0xFF, 0x5C, 0x7A)

RESET = "\033[0m"
BOLD = "\033[1m"


def colour_enabled(stream=sys.stdout):
    if os.environ.get("NO_COLOR"):
        return False
    if os.environ.get("FORCE_COLOR"):
        return True
    return stream.isatty()


def _foreground(rgb):
    return "\033[38;2;%d;%d;%dm" % rgb


def _background(rgb):
    return "\033[48;2;%d;%d;%dm" % rgb


def paint(text, rgb, bold=False):
    if not colour_enabled():
        return text
    return (BOLD if bold else "") + _foreground(rgb) + text + RESET


def spaced(text):
    """Uppercase with letter spacing, like the site's kickers and nav labels."""
    return " ".join(text.upper())


def tag(text):
    """A white badge with dark text, like the site's game tags."""
    label = " %s " % text.upper()
    if not colour_enabled():
        return "[%s]" % text.upper()
    return BOLD + _background(TAG_BACKGROUND) + _foreground(TAG_TEXT) + label + RESET


def gradient_bar(width):
    """The site's banner gradient: deep purple, primary in the middle, deep purple again."""
    if not colour_enabled():
        return "-" * width
    cells = []
    for i in range(width):
        position = i / max(width - 1, 1)
        # 0 -> 0.55 rises to the primary colour, 0.55 -> 1 falls back
        if position <= 0.55:
            amount = position / 0.55
        else:
            amount = (1 - position) / 0.45
        rgb = tuple(round(deep + (primary - deep) * amount) for deep, primary in zip(DEEP_PURPLE, PRIMARY))
        cells.append(_background(rgb) + " ")
    return "".join(cells) + RESET


def banner(subtitle):
    width = 52
    print(gradient_bar(width))
    print(paint(spaced("NightSight Recomp SDK"), TEXT, bold=True))
    print(paint(subtitle, MUTED))
    print(gradient_bar(width))
    print()


def kicker(text):
    """A section label in the accent colour."""
    print(paint(spaced(text), ACCENT, bold=True))


def item(label, value="", width=14):
    """A label and its value; labels are padded to width so the values line up."""
    padded = label.ljust(width) if value else label
    print("  " + paint(padded, TEXT, bold=True) + ("  " + paint(value, MUTED) if value else ""))


def ok(text):
    print("  " + paint("●", PRIMARY) + " " + text)


def fail(text):
    print("  " + paint("✕", FAILURE, bold=True) + " " + text)


def note(text):
    print("  " + paint(text, MUTED))


def error(text):
    sys.stdout.flush()   # after what was already printed, not before it
    print(paint("error:", FAILURE, bold=True) + " " + text, file=sys.stderr)
