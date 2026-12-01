#!/usr/bin/env python3
"""Verifică proba de gri a aplicației de punere în funcțiune, rulată în emulator.

    emu/gray.py DOSAR_EMU

Rularea din test.sh apasă ÎNAPOI lung (proba, cu 4 și 10 cadre), ÎNAINTE scurt
(gri închis +1), ÎNAINTE lung (gri deschis +1), apoi MENIU. Fiecare probă dă
două cadre: trecerea alb-negru (PBM) și trecerea din registre (PGM). Se
verifică ordinea nuanțelor în cele patru benzi și că un cadru în plus
luminează banda reglată. Tonul exact nu înseamnă nimic aici: modelul panoului
mișcă pixelul cu un pas presupus pe cadru.
"""
import sys
from pathlib import Path

W, H = 240, 416
TOP, BAND = 34, 72  # GRAY_TOP și GRAY_BAND din firmware/main/screen_bringup.c


def read_pgm(path):
    data = path.read_bytes()
    parts = data.split(maxsplit=4)
    if parts[0] != b"P5" or int(parts[1]) != W or int(parts[2]) != H:
        raise ValueError(f"{path.name}: nu e un PGM {W}x{H}")
    return parts[4]


def bands(pix):
    # La dreapta textului, la mijlocul fiecărei benzi.
    return [pix[(TOP + i * BAND + BAND // 2) * W + 200] for i in range(4)]


def main():
    out = Path(sys.argv[1])
    pgms = sorted(out.glob("*.pgm"))
    if len(pgms) != 3:
        print(f"de așteptat 3 cadre PGM, sunt {len(pgms)}")
        return 1
    b = [bands(read_pgm(p)) for p in pgms]
    for p, v in zip(pgms, b):
        print(f"{p.name}: negru {v[0]}, gri închis {v[1]}, gri deschis {v[2]}, alb {v[3]}")
    ok = all(v[0] == 0 and 0 < v[1] < v[2] < 255 and v[3] == 255 for v in b)
    ok = ok and b[1][1] > b[0][1] and b[1][2] == b[0][2]  # ÎNAINTE scurt: doar gri închis
    ok = ok and b[2][2] > b[1][2] and b[2][1] == b[1][1]  # ÎNAINTE lung: doar gri deschis
    print("bine" if ok else "nuanțele nu sunt în ordinea așteptată")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
