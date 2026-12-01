#!/usr/bin/env python3
"""Căderea de curent la fiecare pas: nu se pierde nimic din ce ține minte cititorul.

    sim/test/crash.py SIM_CRASH SIM CARTE.ibv [--keys "..."]

Rulează scenariul o dată ca să numere pașii care schimbă cardul (sim/crash.c),
apoi, pentru fiecare pas N, îl rulează pe un card nou care „pierde curentul”
chiar înainte de pasul N. După fiecare cădere:

- starea citită de pe card (`sim state`: cărțile recente, poziția și semnele
  fiecăreia) e cea de dinaintea scrierii întrerupte sau cea de după ea, nimic
  altceva: o poziție sau o listă de semne pierdută e o greșeală;
- dispozitivul pornește din nou pe cardul acela și deschide cartea.

Indexurile `.pg` și lista paginărilor nu intră în stare: sunt o memorie de
lucru, care se reface. Iese cu 0 dacă toate căderile trec.
"""
import argparse
import os
import shutil
import subprocess
import sys
import tempfile

UI_KEYS = "m m n n m n n m M n m n n n m m p M n"
CRASHED = 99


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("sim_crash")
    ap.add_argument("sim")
    ap.add_argument("book")
    ap.add_argument("--keys", default=UI_KEYS)
    a = ap.parse_args()
    work = tempfile.mkdtemp(prefix="cadere.")

    def run(at=None, log=None):
        """Scenariul pe un card nou. Întoarce (codul de ieșire, cardul)."""
        card = os.path.join(work, "card")
        shutil.rmtree(card, ignore_errors=True)
        os.makedirs(os.path.join(card, "perf"))
        shutil.copy(a.book, card)
        out = os.path.join(work, "out")
        shutil.rmtree(out, ignore_errors=True)
        os.makedirs(out)
        env = dict(os.environ, IBV_CRASH_ROOT=card)
        if at is not None:
            env["IBV_CRASH_AT"] = str(at)
        if log:
            env["IBV_CRASH_LOG"] = log
        r = subprocess.run([a.sim_crash, "ui", card, "-o", out, "--idle", "--keys", a.keys],
                           env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        return r.returncode, card

    def state(card):
        return subprocess.run([a.sim, "state", card], capture_output=True, text=True, check=True).stdout

    log = os.path.join(work, "pasi.txt")
    code, card = run(log=log)
    if code:
        sys.exit("scenariul fără cădere a ieșit cu %d" % code)
    with open(log, encoding="utf-8") as f:
        steps = [line.split(" ", 2) for line in f.read().splitlines()]
    final = state(card)
    total = len(steps)
    # Fiecare scriere începe cu deschiderea unui fișier; căderea chiar înainte
    # de deschidere lasă starea de dinaintea ei.
    starts = [int(n) for n, kind, _ in steps if kind == "deschide"]

    states, bad = {}, []
    for n in range(1, total + 1):
        code, card = run(at=n, log=log)
        with open(log, encoding="utf-8") as f:
            seen = [line.split(" ", 2) for line in f.read().splitlines()]
        if code != CRASHED or seen != steps[:n]:
            bad.append("%d  pașii diferă de rularea întreagă (ieșire %d)" % (n, code))
            continue
        states[n] = state(card)
        out = os.path.join(work, "out")
        boot = subprocess.run([a.sim, "ui", card, "-o", out, "--idle", "--keys", "m n"],
                              stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        if boot.returncode:
            bad.append("%d  %s %s: nu mai pornește (ieșire %d)" % (n, steps[n - 1][1], steps[n - 1][2], boot.returncode))
    states[total + 1] = final

    for n in range(1, total + 1):
        if n not in states:
            continue
        begin = max(s for s in starts if s <= n)
        end = next((s for s in starts if s > n), total + 1)
        if states[n] not in (states.get(begin), states.get(end)):
            _, kind, path = steps[n - 1]
            bad.append("%d  înainte de „%s %s”: starea nu e nici cea de dinainte, nici cea de după\n%s" % (
                n, kind, path, "".join("      " + line + "\n" for line in states[n].splitlines())))

    shutil.rmtree(work)
    for line in bad:
        print("  " + line)
    print("%d pași, %d scrieri, %d căderi greșite" % (total, len(starts), len(bad)))
    sys.exit(1 if bad else 0)


if __name__ == "__main__":
    main()
