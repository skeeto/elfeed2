#!/usr/bin/env python3
"""Replay a yt-dlp log at 10 lines per second.

Drop-in replacement for yt-dlp in the elfeed2 config. Ignores all
arguments. Replays yt-dlp-log next to this script if present (a
real capture), otherwise a built-in synthetic one. Since elfeed2
passes --newline, all output uses \\n.

    yt-dlp-program /path/to/fake-ytdlp.py
"""

import os
import re
import time


def progress(total, unit, steps):
    # Real captures carry many \r-separated progress updates on one
    # line, which is what the splitting below exists to exercise.
    updates = []
    for i in range(1, steps + 1):
        pct = 100.0 * i / steps
        eta = (steps - i) // 2
        updates.append("[download] %5.1f%% of %8.2f%s at   10.00MiB/s "
                       "ETA 00:%02d" % (pct, total, unit, eta))
    updates.append("[download] 100%% of %8.2f%s in 00:00:05 at "
                   "10.00MiB/s   " % (total, unit))
    return "\r" + "\r".join(updates)


SAMPLE = "\n".join([
    "[youtube] Extracting URL: https://www.youtube.com/watch?v=xxxxxxxxxxx",
    "[youtube] xxxxxxxxxxx: Downloading webpage",
    "[youtube] xxxxxxxxxxx: Downloading m3u8 information",
    "[info] xxxxxxxxxxx: Downloading 1 format(s): 337+251",
    "[download] Destination: Fake video [xxxxxxxxxxx].f337.webm",
    progress(114.29, "MiB", 40),
    "[download] Destination: Fake video [xxxxxxxxxxx].f251.webm",
    progress(555.40, "KiB", 10),
    '[Merger] Merging formats into "Fake video [xxxxxxxxxxx].webm"',
    "Deleting original file Fake video [xxxxxxxxxxx].f337.webm "
    "(pass -k to keep)",
    "Deleting original file Fake video [xxxxxxxxxxx].f251.webm "
    "(pass -k to keep)",
]) + "\n"

log_path = os.path.join(os.path.dirname(os.path.abspath(__file__)), "yt-dlp-log")

try:
    with open(log_path) as f:
        raw = f.read()
except FileNotFoundError:
    raw = SAMPLE

# The captured log has \r-separated progress updates concatenated on
# single lines.  Split them apart into individual output lines.
lines = []
for line in raw.split("\n"):
    if not line:
        continue
    parts = re.split(r"(?=\[download\])", line)
    for part in parts:
        part = part.strip()
        if part:
            lines.append(part)

for line in lines:
    print(line, flush=True)
    time.sleep(0.1)
