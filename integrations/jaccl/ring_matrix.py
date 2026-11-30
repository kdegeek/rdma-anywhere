#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
"""ring_matrix.py - the JACCL device matrix of a set of hosts joined by cables.

On routed links (RDMANY_BACKEND=tb-route or sim-route, the engine's design notes section
15) a verbs device is a virtual link: (one of the host's cables, a far node).
JACCL wants, for every pair of ranks, the name of the device each rank uses
toward the other, and both ranks must name the two ends of the same path.
This tool derives the matrix from the cabling.

    ring_matrix.py --ring 1,2,3,4            a closed ring in that order; each
                                             node's cable 0 leads to the node
                                             before it, cable 1 to the node after
    ring_matrix.py --links 1:3,2 2:1,3 3:2,1 any cabling: node:neighbour on its
                                             cable 0,neighbour on its cable 1
                                             ("-" for no cable)
Options:
    --nodes LIST   RDMANY_NODES as every host will have it (default: the nodes
                   in ascending order). It fixes the device numbers.
    --ranks LIST   the node of rank 0, rank 1, ... (default: --nodes)
    --kind mesh    every pair, by its shortest path, through relays where the
                   two are not neighbours (default)
    --kind ring    neighbours in rank order only: JACCL's own ring group, no
                   relay needed (rank order must follow the cables)
    --wires 2      mesh: a pair with two paths of equal length gets both, as two
                   wires; with --all-paths every pair gets its two paths
    --show         print the paths chosen, on stderr

A device is named rdmany<i>, i = cable * (members - 1) + position of the far node
among the other members in --nodes order: the order in which the library lists
them (rdmany_info -l prints the same list on a host).
Cable numbers are the lower link driver's: on the simulated cable the order of
the ports in RDMANY_SIM; on macOS the order of the cables by the pair of
Thunderbolt domain identifiers, which rdmany_info -l shows once the cables are in.
"""
import argparse
import json
import sys


def parse_args():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--ring")
    ap.add_argument("--links", nargs="*")
    ap.add_argument("--nodes")
    ap.add_argument("--ranks")
    ap.add_argument("--kind", choices=("mesh", "ring"), default="mesh")
    ap.add_argument("--wires", type=int, default=1)
    ap.add_argument("--all-paths", action="store_true")
    ap.add_argument("--show", action="store_true")
    return ap.parse_args()


def cabling(args):
    """node -> [neighbour on cable 0, neighbour on cable 1] (None: no cable)"""
    links = {}
    if args.ring:
        ring = [int(x) for x in args.ring.split(",")]
        n = len(ring)
        for i, node in enumerate(ring):
            links[node] = [ring[(i - 1) % n], ring[(i + 1) % n]]
    elif args.links:
        for item in args.links:
            node, _, rest = item.partition(":")
            links[int(node)] = [None if x in ("-", "") else int(x) for x in rest.split(",")]
    else:
        sys.exit("ring_matrix.py: give --ring or --links")
    for node, nb in links.items():
        for cable, other in enumerate(nb):
            if other is not None and (other not in links or node not in links[other]):
                sys.exit(f"ring_matrix.py: node {node} cable {cable} leads to node {other}, which has no cable back")
    return links


def walk(links, src, cable, dst, limit=8):
    """The nodes passed from src, leaving by `cable`, until dst; None if it is not reached.
    A node with two cables passes a burst on by the cable it did not arrive on."""
    path = [src]
    prev, cur = src, links[src][cable] if cable < len(links[src]) else None
    while cur is not None and len(path) <= limit:
        path.append(cur)
        if cur == dst:
            return path
        if cur == src:
            return None
        nxt = [x for x in links[cur] if x is not None]
        if len(nxt) != 2:
            return None                 # one cable: nothing is passed on
        a, b = links[cur][0], links[cur][1]
        # arrival cable: the one that leads back to prev (two cables to the same node: either)
        out = b if a == prev else a
        prev, cur = cur, out
    return None


def main():
    args = parse_args()
    links = cabling(args)
    nodes = [int(x) for x in args.nodes.split(",")] if args.nodes else sorted(links)
    ranks = [int(x) for x in args.ranks.split(",")] if args.ranks else list(nodes)
    for r in ranks:
        if r not in links or r not in nodes:
            sys.exit(f"ring_matrix.py: rank node {r} is not in the cabling or not in --nodes")

    def device(node, cable, far):
        others = [x for x in nodes if x != node]
        return f"rdmany{cable * len(others) + others.index(far)}"

    def paths(a, b):
        """every path from a to b as (cable at a, nodes), shortest first"""
        found = []
        for cable in range(len(links[a])):
            p = walk(links, a, cable, b)
            if p:
                found.append((cable, p))
        return sorted(found, key=lambda x: (len(x[1]), x[0]))

    size = len(ranks)
    matrix = [[None] * size for _ in range(size)]
    for i in range(size):
        for j in range(i + 1, size):
            a, b = ranks[i], ranks[j]
            if args.kind == "ring" and not (j == i + 1 or (i == 0 and j == size - 1)):
                continue
            fwd = paths(a, b)
            if not fwd:
                sys.exit(f"ring_matrix.py: no path between nodes {a} and {b}")
            if args.kind == "ring":
                fwd = [p for p in fwd if len(p[1]) == 2]
                if not fwd:
                    sys.exit(f"ring_matrix.py: ranks {i} and {j} (nodes {a}, {b}) are not neighbours: "
                             "a ring group needs the rank order to follow the cables")
                chosen = fwd[:1]
            elif args.all_paths:
                chosen = fwd[:2]
            elif args.wires >= 2 and len(fwd) >= 2 and len(fwd[0][1]) == len(fwd[1][1]):
                chosen = fwd[:2]
            else:
                chosen = fwd[:1]
            mine, theirs = [], []
            for cable, p in chosen:
                # the far end uses the cable by which this very path arrives
                back = [c for c, q in paths(b, a) if q == p[::-1]]
                if not back:
                    sys.exit(f"ring_matrix.py: the path {p} has no way back")
                mine.append(device(a, cable, b))
                theirs.append(device(b, back[0], a))
                if args.show:
                    print(f"nodes {a}-{b}: {'-'.join(map(str, p))} ({len(p) - 1} cable(s)): "
                          f"{mine[-1]} on node {a}, {theirs[-1]} on node {b}", file=sys.stderr)
            if len(mine) == 1:
                matrix[i][j], matrix[j][i] = mine[0], theirs[0]
            else:
                matrix[i][j], matrix[j][i] = mine, theirs
    if args.kind == "mesh" and args.wires >= 2 or args.all_paths:
        # JACCL takes the smallest wire count over all pairs: say so when they differ
        counts = {len(c) if isinstance(c, list) else 1 for row in matrix for c in row if c is not None}
        if len(counts) > 1 and args.show:
            print("note: pairs have different wire counts; JACCL uses the smallest for every pair", file=sys.stderr)
    json.dump(matrix, sys.stdout)
    sys.stdout.write("\n")


if __name__ == "__main__":
    main()
