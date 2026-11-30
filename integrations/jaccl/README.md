# JACCL (MLX's RDMA collectives)

Patches against JACCL, the RDMA collectives library inside MLX
(`mlx/distributed/jaccl/lib`, https://github.com/ml-explore/mlx), and the
scripts that build and run it over `rdmany`. The patches are under MLX's
licence (MIT); the scripts under this tree's default (`COPYING.md`).

- `jaccl-rdmany.patch`: JACCL on Linux, against the engine's library or the
  stock verbs library with the provider. macOS behaviour is unchanged: every
  change is new and off by default (`JACCL_RDMA_LIBRARY`,
  `JACCL_STATIC_VERBS`, `JACCL_ANY_PLATFORM`) or guarded by `__APPLE__` /
  Darwin. Apply it from `mlx/distributed/jaccl/lib` with `patch -p1`.
- `jaccl-v0.32.4-raise-on-failure.patch`: JACCL raises on a failed
  completion (below).
- `build.sh`, `build-static-provider.sh`: build JACCL on Linux against the
  engine's library, or as static programs through the stock verbs library
  and the provider.
- `run_sim.sh`, `run_ring_sim.sh`, `ring_matrix.py`: run a JACCL program on
  several ranks over the simulated links (one cable, or a ring of hosts with
  relays) and write the device matrix of a set of hosts joined by cables.
- `allreduce_pctl.cpp`: the distribution of the time of each `all_sum` call.

## A failed completion raises

`jaccl-v0.32.4-raise-on-failure.patch` makes JACCL check what it polls:

- every completion that is not a success raises a `std::runtime_error` that
  names the status, the operation, the queue pair and the peer rank;
- a negative return from polling the completion queue raises too;
- a collective whose work runs on JACCL's thread pool rethrows what a worker
  threw: the pool waited for its futures with `wait()`, which drops an
  exception, and now also calls `get()`;
- `Config()` sets `prefer_ring` to false, its documented default; it was left
  uninitialised, so a configuration built by hand read whatever bytes were
  there, and two ranks could choose different topologies.

It applies to JACCL as in MLX v0.32.4 (commit `36969c0`), alone or with
`jaccl-rdmany.patch`, in either order (each order checked with `git apply
--check` and `patch --dry-run` on a clean v0.32.4).

Why: stock JACCL does not read a completion's status, so when a peer failed
it went on and returned wrong sums with no error. Under this provider's
default, `RDMANY_ON_LINK_LOSS=abort`, the provider stops the process in the
cases seen (`docs/semantics.md`, "When a queue pair fails"); with
`RDMANY_ON_LINK_LOSS=error` the queue pairs fail and their requests complete
with errors, and this patch is what makes JACCL raise on them instead of
going on.
