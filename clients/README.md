# Client programs

The chat client talks to the daemon over its UNIX sockets: a single self-contained C file in
[`chat/`](chat/README.md) (433 band, needs ncurses). Its filename carries its version number.

It looks for the sockets in `/run/loraham`, where the systemd deployment puts them. For a daemon
started by hand, name them with `--data-socket` and `--conf-socket`, as below.

## Start a daemon first

The daemon is one process per band and needs to be told which band, which board and where to put
its files:

```bash
mkdir -p ~/loraham-run && chmod 700 ~/loraham-run          # sockets and locks, yours alone

LORAHAM_SOCKET_DIR=~/loraham-run LORAHAM_RUNTIME_DIR=~/loraham-run \
  ./loraham_daemon --radio 433 --hw loraham
```

Then, in another terminal, the chat client with that daemon's two sockets:

```bash
./loraham_chat --data-socket ~/loraham-run/lora433.sock --conf-socket ~/loraham-run/loraconf433.sock
```

| | |
|---|---|
| `--radio 433` | mandatory; one process per band. For 868 as well, run a second process with `--radio 868` and the **same** lock directory |
| `--hw loraham` | which board is fitted. `loraham` is the default; see [hardware.md](../docs/hardware.md) for the others |
| `LORAHAM_SOCKET_DIR` | the folder of the sockets. Without it the sockets go to `/run/loraham`, which only the systemd deployment creates |
| `LORAHAM_RUNTIME_DIR` | the lock directory. Without it the daemon fails closed on `/run/lock/loraham`; with a group-writable one it refuses that too |

## Licence

    Copyright (c) 2020-2026 Alexander Walter
    Licensed under the GNU GPL v3 (see ../LICENSE)

The licence header is also at the top of the source file.
