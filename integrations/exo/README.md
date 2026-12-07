# exo

exo (https://github.com/exo-explore/exo) over this project's Thunderbolt
cables, on Macs. The guide is `docs/exo-on-macs.md`.

exo, MLX and JACCL are used unchanged: exo at commit
`a60b95698ca81737d367443674dd5563cbc9559b` (0.3.70), installed from source,
with MLX 0.32.4 (exo's own pin) as its wheels ship it.

| File | What it is |
|---|---|
| `exo-node.sh` | starts one node with what it needs, for the exo process only: a folder holding `librdma.dylib`, a link to our library, first on `DYLD_LIBRARY_PATH` (JACCL opens it by that name); each cable's device named as exo names its port; the `rdma_ctl` stand-in first on `PATH`; one lane per cable on the same wire hop at every end. In the foreground, or as a job of the Mac's graphical session |
| `rdma_ctl` | a stand-in for Apple's `rdma_ctl`, for exo's check "is RDMA enabled?": it answers `status` only, says in every answer that it is not Apple's tool, and says "enabled" only when this project's library lists a device. Never install it in a system path |
| `exo-rdma-available.patch` | the other way, optional: a three-line change to exo `a60b956` (with its test) after which exo takes `EXO_RDMA_AVAILABLE=1` for that check; `STANDIN=0` makes `exo-node.sh` use it. Under exo's licence (Apache-2.0) |

Nothing here has been sent to the exo project.
