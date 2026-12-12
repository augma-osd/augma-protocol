# augma-protocol

C11 IPC protocol and broadcast feed library used by Augma, its players, and
the data-broadcast host.

- `augma-protocol`: framed Unix-socket control messages and sideband headers.
- `augma-feed`: broadcast carousel cache and feed writer.
- `augma-proto-dump`: inspect control and sideband streams.

B60 feeds carry the current caption component tags and live timed-text documents
and resources. Interactive hosts report caption subscriptions to the OSD so the
application and native caption renderer do not display the same captions twice.

## Build

Requires Meson, Ninja and a C compiler. The feed library uses POSIX threads.

```sh
meson setup build --prefix=/usr
meson compile -C build
meson test -C build
sudo meson install -C build
```

The Debian development package is `libaugma-protocol-dev`.

## License

MIT; see `LICENSE`.
