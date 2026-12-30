# hangfs

Test-only libfuse3 filesystem. Run `hangfs MOUNTPOINT CONTROL_FIFO` as the normal
user. It lists `one`, `two` and `sub`; `sub` is empty. No user files are changed.

Commands on stdin or the recovery FIFO are newline-terminated:

| # | Command | Effect |
|---|---|---|
| 1 | `hang open /` | Block opening the root folder |
| 2 | `hang read /` | Block reading its names |
| 3 | `hang facts /one` | Block lookup/getattr for this name only |
| 4 | `release facts /one` | Release that gate only |
| 5 | `release-all` | Release every gate |
| 6 | `stop` | Release everything, then unmount with fusermount3 and exit |

`open` and `read` also accept `/sub`; `facts` accepts `/`, `/sub`, `/one`
and `/two`. stdout reports `ready`, `ok COMMAND`, `blocked OP PATH` and
`released OP PATH`. Attribute and entry caches are disabled.

Add `--interruptible` after the FIFO argument to enable libfuse's `intr`
support. A gated callback then returns `EINTR` when its client is interrupted,
reporting `interrupted OP PATH` without opening the gate. By default interrupts
are ignored, including after the client's main thread has returned.

EOF on stdin releases all gates and unmounts, including after a test crash.
Shutdown lets released directory readers close before unmounting, so libfuse
can free their directory handles.
The test also releases and removes its stale `fuse.hangfs` mounts at startup
through their recovery FIFOs. Test mounts stay below `$TMPDIR/fioqml-hang`.
