# Client programs

The chat client talks to the daemon over its UNIX sockets: a single self-contained C file in
[`chat/`](chat/README.md) (433 band, needs ncurses). Its filename carries its version number.

It looks for the sockets under `/run/loraham` first and falls back to `/tmp`. The test is whether
the `/run` path exists *and is a socket*, so the same binary works under the systemd deployment,
next to a daemon started by hand with `LORAHAM_SOCKET_DIR=/tmp`, and with the
[archived single-file daemons](../archive/README.md), which only ever create `/tmp` sockets.

## Start a daemon first

The daemon is one process per band and needs to be told which band, which board and where to put
its files:

```bash
mkdir -p ~/loraham-run && chmod 755 ~/loraham-run          # lock dir, not group-writable

LORAHAM_SOCKET_DIR=/tmp LORAHAM_RUNTIME_DIR=~/loraham-run \
  ./loraham_daemon --radio 433 --hw loraham
```

| | |
|---|---|
| `--radio 433` | mandatory; one process per band. For 868 as well, run a second process with `--radio 868` and the **same** lock directory |
| `--hw loraham` | which board is fitted. `loraham` is the default; see [hardware.md](../docs/hardware.md) for the others |
| `LORAHAM_SOCKET_DIR=/tmp` | without it the sockets go to `/run/loraham`, which only the systemd deployment creates |
| `LORAHAM_RUNTIME_DIR` | the lock directory. Without it the daemon fails closed on `/run/lock/loraham`; with a group-writable one it refuses that too |

## Licence

    Copyright (c) 2020-2026 Alexander Walter
    Licensed under the GNU GPL v3 (see ../LICENSE)

The licence header is also at the top of the source file.
