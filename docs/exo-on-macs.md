# exo on Macs, over Thunderbolt cables

exo splits a language model across several Macs. With this project, the
traffic between the parts of the model goes over a Thunderbolt cable as RDMA
(exo's "MLX RDMA" instances, through MLX's JACCL). That includes Macs that
Apple's own RDMA does not serve, such as M1 Macs. exo's control traffic
stays on your ordinary network.

exo, MLX and JACCL are used as they are: nothing of them is changed. A small
script of this project (`integrations/exo/exo-node.sh`) starts each node
with the settings it needs.

This set-up, stock exo with no patch, ran on 2026-12-01:

| Mode | Prompt, tokens/s (128 / 512) | Generation, tokens/s (128 / 512) |
|---|---|---|
| kernel-mediated | 108.3 / 130.3 | 20.69 / 20.65 |
| ring | 112.7 / 137.5 | 20.69 / 20.62 |

- **Conditions:** two Mac mini M1 (16 GB and 8 GB), one Thunderbolt cable,
  exo `a60b956` unpatched, MLX 0.32.4, `mlx-community/Qwen3.5-9B-4bit` in
  tensor halves. exo's own benchmark: prompts of 128 and 512 tokens, 128
  generated, means of 3 runs after a warm-up. exo's discovery ran over a
  direct Ethernet cable.
- **Why both modes give the same rate:** generation is bound by each M1's
  memory bandwidth for its half of the model.

The table below was measured the day before, with an earlier set-up that
patched exo, over the same transport.

## What you get

Measured on 2026-11-30: a prompt of 128 or 512 tokens, then 128 tokens
generated, three runs after a warm-up, ring mode, one cable between each
pair of Macs. Model `mlx-community/Qwen3.5-9B-4bit` (5.98 GB) unless stated
otherwise. Each figure names its tool: exo's own benchmark, MLX's
`mlx_lm.benchmark`, or the project's harness in the manner of
`mlx_lm.benchmark`, which reads about 5 % above exo's on the same
configuration.

| Macs | Generation, tokens/s | Measured by |
|---|---|---|
| one Mac mini M1 (16 GB), alone | 12.7 | exo's benchmark |
| two Mac mini M1 (16 GB and 8 GB), the model split in halves (tensor mode) | 20.7 | exo's benchmark |
| a Mac mini M1 and a MacBook Pro M5 Max, in halves | 20.6 (the M1's half sets the pace) | exo's benchmark |
| the MacBook Pro M5 Max alone | 104.6 | `mlx_lm.benchmark` |
| `mlx-community/Qwen3.8-27B-4bit` (16.05 GB): one 16 GB Mac mini M1 cannot hold it; with a MacBook Pro M5 Max, in halves | 7.1 | exo's benchmark |

- Splitting a model pays when the Macs are alike, or when one Mac cannot
  hold the model. A much faster Mac alone beats it paired with a slower one.
- With three Macs, exo's tensor mode refuses most models (step 6).
  - An uneven split of 2 : 1 : 1 over a MacBook Pro M5 Max and two Mac mini
    M1 gave 33.1 tokens/s on the 9B model (the harness), through the
    project's own launcher, outside exo. That launcher is not in this tree
    yet.
  - exo's pipeline mode over the same three Macs gave 17.4 with equal thirds,
    and 41.0 with exo's own split, which puts most layers on the M5 (exo's
    benchmark).
- No comparison against a wired network was measured.

## What you need

- Two or four Macs (tensor mode, step 6), each installed with
  `docs/install-macos.md`: the kernel extension loaded and the verbs library
  built, from the same release on every Mac.
- One cable between each pair of Macs that will share a model. With more
  than one Thunderbolt path between Macs (three in a triangle, for
  instance), take the ports out of macOS's Thunderbolt Bridge first
  (`docs/install-macos.md`, section 7). exo's own set-up already removes the
  bridge; this toolkit's install script does it too, unless it was run with
  `keep-bridge` (then `sudo rdmany_tb_bridge free` on each Mac).
- A network between the Macs for exo's own traffic that carries link-local
  IPv6 multicast, which exo uses to find its peers: a wired network or a
  typical home Wi-Fi, not a guest or office Wi-Fi that isolates its
  clients.
- Enough free memory on every Mac for its share of the model, and enough
  disk space for the whole model on every Mac: exo puts a copy on each node.
- These exact versions, which the runs used:
  - exo at commit `a60b95698ca81737d367443674dd5563cbc9559b` (0.3.70);
  - MLX 0.32.4 (exo's own pin; the PyPI wheels `mlx` and `mlx-metal`,
    unchanged, JACCL included);
  - Python 3.13.

## 1. Install exo from source (each Mac)

```sh
mkdir -p ~/exo-rdmany && cd ~/exo-rdmany
curl -L -o exo.tar.gz https://github.com/exo-explore/exo/archive/a60b95698ca81737d367443674dd5563cbc9559b.tar.gz
mkdir exo && tar xzf exo.tar.gz -C exo --strip-components=1
```

Then install it from this source tree into `~/exo-rdmany/venv`, as exo's own
README says ("Run from source", with `uv` and Python 3.13: create the venv,
install exo's Python dependencies in editable mode, build `exo_rs` with
`maturin`, and build the dashboard with `npm`). Do not use exo's
packaged app: macOS keeps a packaged, hardened app from loading our
library.

**You should see** MLX at 0.32.4:

```sh
~/exo-rdmany/venv/bin/python -c 'import mlx.core as mx; print(mx.__version__)'
# 0.32.4
```

## 2. Start a node on each Mac

On every Mac, the same command:

```sh
sh ~/rdma-anywhere/integrations/exo/exo-node.sh run
```

What it does, for the exo process only:
- **It links JACCL to our library.** JACCL opens `librdma.dylib` by that
  name, so the script puts first on `DYLD_LIBRARY_PATH` a folder with a link
  of that name to our verbs library.
- **It names each cable's device as exo names that cable's port**
  (`rdma_en2`, ...), so that JACCL opens the devices exo chose.
- **It answers exo's question "is RDMA enabled?"** exo asks `rdma_ctl
  status`, Apple's tool for Apple's RDMA, before it uses RDMA. The script
  puts a stand-in for that command first on exo's `PATH`, in its own folder,
  never in a system path. The stand-in is `integrations/exo/rdma_ctl`, and
  every answer says it is a stand-in and not Apple's tool. It says "enabled"
  only when our library lists a device.
- **It sets the transport's options:** the same wire hop at every end, and
  one lane per cable.

Another way, measured at the same rate: a three-line change to exo that lets
`EXO_RDMA_AVAILABLE=1` stand for that check, with `STANDIN=0`.

- **Run it from Terminal at the Mac**, not over ssh. At the first start,
  macOS asks whether Python may find devices on your local network: click
  **Allow**. A process started over ssh is never asked and stays blocked.
- To start a node over ssh once that permission is given, use `start` in
  place of `run`. The node then runs as a job of the Mac's graphical
  session; `stop` ends it, and the log is in `~/exo-rdmany/run/`.
- Several cables per Mac need nothing more: exo sees each port, and the
  script names each cable's device.
- `MODE=ring` is faster. It needs the extension built with a trust ceiling
  of 2 (`docs/install-macos.md`, section 4).
- Use the same exo version and the same API port (`API_PORT`, 52415 by
  default) on every Mac.

## 3. Check that the cluster sees the cables

Open exo's dashboard at `http://localhost:52415` on any node. Each cable is
drawn as an edge labelled "RDMA". Or ask the API:

```sh
curl -s http://localhost:52415/state | python3 -m json.tool | grep -E '"enabled"|RdmaIface'
```

**You should see** `"enabled": true` once for each node, and a
`sourceRdmaIface` / `sinkRdmaIface` pair for each cable, naming the devices
as exo names the ports (for example `rdma_en3` on one Mac and `rdma_en2` on
the other). When a model runs, each node's log names the same devices
(`MLX_IBV_DEVICES ... [[null, "rdma_en3"], ["rdma_en2", null]]`), then
`mlx distributed initialization complete`.

The device names (`rdma_<enX>`) come from the library's default interface
naming mode on macOS (`RDMANY_DEVICE_NAMES=interface`); run `ibv_devices` to
see them yourself. Right after the nodes find each other, wait about 25 s
before you place a model: until then exo may not offer the whole group.

## 4. Run a model across the Macs

In the dashboard, choose the model. Under **Advanced Options**, choose
**Split by: Tensor** and **Connection: RDMA over Thunderbolt**, then launch.
exo downloads the model to every node first.

Then ask it, with exo's OpenAI-style API:

```sh
curl -N -X POST http://localhost:52415/v1/chat/completions \
  -H 'Content-Type: application/json' \
  -d '{"model": "mlx-community/Qwen3.5-9B-4bit", "messages": [{"role": "user", "content": "Hello"}], "stream": true}'
```

## 5. Stop

Delete the model's instance in the dashboard (or
`curl -X DELETE http://localhost:52415/instance/<id>`). Wait until it is
gone, then stop the nodes (Ctrl-C, or `exo-node.sh stop`). In ring mode,
stop the nodes only after the instance is gone.

## 6. When exo refuses

- **"Not enough memory", or "can use only about ... GB".**
  - exo counts the memory that is free now. Other applications and the
    file cache hold some of it.
  - Close the other applications and run `sudo purge` on each Mac, then try
    again. On a 16 GB Mac mini M1, `sudo purge` took the memory exo could use
    from 7.4 to 10.3 GB, which made the 27B model's half fit.
- **No tensor placement on three Macs.**
  - In tensor mode the number of Macs must divide the model's sizes, among
    them its key-value heads (4 for the models above): 2 or 4 Macs, never 3.
  - With three Macs use pipeline mode (**Split by: Pipeline**), which runs
    on any number of Macs. For a single stream of tokens it is slower than
    tensor mode.
- **The peers do not find each other.**
  - *Discovery:* stock exo finds its peers by multicast only (UDP 52413,
    `ff12::e0a1:de89`). A network that does not carry it (a guest or office
    Wi-Fi that isolates its clients) leaves each Mac alone in a cluster of
    one. exo's bootstrap-peers option is disabled in this version. Use a
    wired network, or a home Wi-Fi that lets devices talk to each other.
  - *Local Network* ("No route to host" in the log): macOS asks once per
    Python binary, and a node started over ssh is never asked. Start the
    first node from the Mac's Terminal and click **Allow** (step 2).
- **No RDMA edge between the nodes.** Check the script's first lines: the
  stand-in must say "enabled". Check that `RDMANY_DEVICE_NAMES=interface
  ibv_devices` lists `rdma_en` names, and that every node runs the same exo
  build.

More in `docs/troubleshooting.md`.
