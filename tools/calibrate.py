"""Turn a Creator Matching Engine database dump into per-niche view quantiles.

Only aggregates leave this script: no channel names, ids or individual numbers.

    pg_restore -a -t creator -t video -t video_stats crawl.dump -f crawl.sql
    python3 tools/calibrate.py crawl.sql > data/niches.csv
"""

import re
import sys
from collections import defaultdict
from statistics import median

# A creator belongs to the niche whose keywords it uses most.
NICHES = {
    "FASHION": r"\b(hijab|modest|abaya|fashion|outfits?|style|styling|lookbook|scarf|wear)\b",
    "BEAUTY": r"\b(beauty|makeup|skincare|skin|hair|fragrance|perfume)\b",
    "FOOD": r"\b(food|recipes?|cook(?:ing)?|halal food|restaurants?|iftar|kitchen|baking|eat(?:ing)?)\b",
    "FAMILY": r"\b(family|mum|mom|kids?|parent(?:ing)?|children|baby|homeschool|marriage)\b",
    "FAITH": r"\b(islam(?:ic)?|quran|allah|prophet|muslim|dawah|hadith|sheikh|prayer|deen)\b",
    "TRAVEL": r"\b(travel(?:ling)?|trip|hotels?|umrah|hajj|flight|tour|vlog in)\b",
}
QUANTILES = (10, 25, 50, 75, 90)


def copy_rows(path):
    """Yield (table, row dict) for each COPY block of a plain-text dump."""
    table = cols = None
    with open(path, encoding="utf-8") as f:
        for line in f:
            if table is None:
                m = re.match(r"COPY public\.(\w+) \((.*?)\) FROM stdin;", line)
                if m:
                    table, cols = m[1], [c.strip() for c in m[2].split(",")]
            elif line.startswith("\\."):
                table = None
            else:
                yield table, dict(zip(cols, line.rstrip("\n").split("\t")))


def quantile(sorted_xs, q):
    pos = (len(sorted_xs) - 1) * q / 100
    lo = int(pos)
    hi = min(lo + 1, len(sorted_xs) - 1)
    return sorted_xs[lo] + (sorted_xs[hi] - sorted_xs[lo]) * (pos - lo)


def main(path):
    text, owner, views = defaultdict(list), {}, {}
    for table, row in copy_rows(path):
        if table == "creator":
            text[row["channel_id"]] += [row["title"], row["description"]]
        elif table == "video":
            text[row["channel_id"]].append(row["title"])
            owner[row["video_id"]] = row["channel_id"]
        elif table == "video_stats" and row["view_count"] != "\\N":
            views[row["video_id"]] = int(row["view_count"])

    per_creator = defaultdict(list)
    for video, channel in owner.items():
        if video in views:
            per_creator[channel].append(views[video])

    niches = defaultdict(list)
    for channel, vs in per_creator.items():
        blob = " ".join(text[channel]).lower()
        hits = {n: len(re.findall(p, blob)) for n, p in NICHES.items()}
        best = max(hits, key=hits.get)
        if hits[best] and len(vs) >= 5:
            niches[best].append(median(vs))

    print("niche,creators," + ",".join(f"views_p{q}" for q in QUANTILES))
    for niche in NICHES:
        xs = sorted(niches[niche])
        print(f"{niche},{len(xs)}," + ",".join(str(round(quantile(xs, q))) for q in QUANTILES))


if __name__ == "__main__":
    main(sys.argv[1])
