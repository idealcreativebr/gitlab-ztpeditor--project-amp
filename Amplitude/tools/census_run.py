"""Census a GIF packet stream (PCSX2 .gs.zst dump, or our runtime's PS2X_GIF_DUMP file), per frame."""
import sys
from census_lib import load, Census

path = sys.argv[1]
want = int(sys.argv[2]) if len(sys.argv) > 2 else 1

frame = 0
c = Census()
seen = False
for rec in load(path):
    if rec is None:
        if frame == want:
            c.report(f"{path} frame {want}")
            seen = True
            break
        frame += 1
        c = Census()
        continue
    if frame == want:
        c.add(rec[0], rec[1])
if not seen:
    c.report(f"{path} frame {want} (no trailing flip; partial)")
