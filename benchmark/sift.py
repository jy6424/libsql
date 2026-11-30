"""
Turn the SIFT corpus into a benchtest workload.

The SIFT files (http://corpus-texmex.irisa.fr/) are flat binary:

    .fvecs   per vector: int32 dim, then dim * float32
    .ivecs   per vector: int32 dim, then dim * int32    (ground truth)
    .bvecs   per vector: int32 dim, then dim * uint8    (SIFT1B)

The output is the same shape workload.py's diskann() produces - a section of
inserts, then a section of searches, split by '---' markers that benchtest.c
times separately - so it drops into the existing harness.

    python3 sift.py base.fvecs query.fvecs > insert_sift.sql
    python3 sift.py base.fvecs query.fvecs --rows 100000 --queries 1000 \
        --compress float16 --metric l2 --groundtruth gt.ivecs

SIFT descriptors are 8 bit values held in float32, so they print as short
integers.  That matters: the SQL for a million 128-dim vectors is large
enough that the formatting dominates generation time.
"""

import argparse
import struct
import sys


def read_vecs(path, limit=None):
    """Yield vectors from a .fvecs / .ivecs / .bvecs file."""
    if path.endswith(".fvecs"):
        itemfmt, itemsz = "f", 4
    elif path.endswith(".ivecs"):
        itemfmt, itemsz = "i", 4
    elif path.endswith(".bvecs"):
        itemfmt, itemsz = "B", 1
    else:
        sys.exit("unknown extension (want .fvecs, .ivecs or .bvecs): " + path)

    n = 0
    with open(path, "rb") as f:
        while limit is None or n < limit:
            head = f.read(4)
            if len(head) < 4:
                break
            dim = struct.unpack("<i", head)[0]
            if dim <= 0 or dim > 1 << 20:
                sys.exit(f"{path}: implausible dimension {dim} at vector {n}")
            body = f.read(dim * itemsz)
            if len(body) < dim * itemsz:
                break  # truncated tail
            yield struct.unpack("<%d%s" % (dim, itemfmt), body)
            n += 1


def fmt(vec):
    """A vector as a libsql vector literal, as short as the values allow."""
    out = []
    for v in vec:
        i = int(v)
        out.append(str(i) if i == v else repr(v))
    return "[" + ",".join(out) + "]"


def main():
    p = argparse.ArgumentParser()
    p.add_argument("base", help="base vectors (.fvecs/.bvecs)")
    p.add_argument("query", nargs="?", help="query vectors; omit for insert only")
    p.add_argument("--rows", type=int, default=None, help="base vectors to insert")
    p.add_argument("--queries", type=int, default=1000)
    p.add_argument("-k", type=int, default=10, help="neighbours per search")
    p.add_argument("--metric", default="l2", choices=["l2", "cosine"])
    p.add_argument("--compress", default=None,
                   choices=["float1bit", "float8", "float16", "floatb16",
                            "float32"],
                   help="compress_neighbors; omit to leave it at the default")
    p.add_argument("--max-neighbors", type=int, default=None)
    p.add_argument("--batch", type=int, default=0,
                   help="wrap inserts in transactions of this many rows "
                        "(0 = one statement per transaction, the default, "
                        "which is what makes this a write-amplification test)")
    p.add_argument("--groundtruth", default=None,
                   help=".ivecs of true neighbours; emits a recall query")
    args = p.parse_args()

    # Read the base set first so the column can be declared with its real
    # dimension rather than one passed in and possibly wrong.
    base = list(read_vecs(args.base, args.rows))
    if not base:
        sys.exit("no vectors read from " + args.base)
    dim = len(base[0])

    idx = ["'type=diskann'", f"'metric={args.metric}'"]
    if args.compress:
        idx.append(f"'compress_neighbors={args.compress}'")
    if args.max_neighbors:
        idx.append(f"'max_neighbors={args.max_neighbors}'")

    w = sys.stdout.write
    w("PRAGMA journal_mode=WAL;\n")
    w(f"CREATE TABLE x ( id INTEGER PRIMARY KEY, embedding FLOAT32({dim}) );\n")
    w(f"CREATE INDEX x_idx ON x( libsql_vector_idx(embedding, "
      f"{', '.join(idx)}) );\n")

    for i, v in enumerate(base):
        if args.batch and i % args.batch == 0:
            if i:
                w("COMMIT;\n")
            w("BEGIN;\n")
        w(f"INSERT INTO x VALUES ({i}, vector('{fmt(v)}'));\n")
    if args.batch:
        w("COMMIT;\n")
    w(f"---inserts ({len(base)} rows, {dim} dim)\n")

    if args.query:
        queries = list(read_vecs(args.query, args.queries))
        for v in queries:
            if len(v) != dim:
                sys.exit(f"query dimension {len(v)} != base dimension {dim}")
            w(f"SELECT id FROM vector_top_k('x_idx', vector('{fmt(v)}'), "
              f"{args.k});\n")
        w(f"---search ({len(queries)} queries, k={args.k})\n")

        if args.groundtruth:
            # One row per query: how many of the k returned are truly among
            # the k nearest.  Printed by benchtest as ordinary query output.
            truth = list(read_vecs(args.groundtruth, len(queries)))
            if len(truth) < len(queries):
                sys.exit("ground truth has fewer rows than queries")
            for v, t in zip(queries, truth):
                want = ",".join(str(x) for x in t[: args.k])
                w(f"SELECT count(*) FROM vector_top_k('x_idx', "
                  f"vector('{fmt(v)}'), {args.k}) WHERE id IN ({want});\n")
            w(f"---recall (sum/{len(queries) * args.k} = recall@{args.k})\n")


if __name__ == "__main__":
    main()
