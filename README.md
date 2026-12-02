# Gaelco Loader

A loader for Gaelco Linux Games

## Supported Games

- Tokyo Cop
- Ring Riders
- Championship Tuning Race

## Download

Grab the latest `GaelcoLoader-x86_64.AppImage` from the
[**Releases**](../../releases) page (the `continuous` prerelease is rebuilt on
every push to `master`), then:

```
chmod +x GaelcoLoader-x86_64.AppImage
./GaelcoLoader-x86_64.AppImage /path/to/rriders.chd
```

The games run straight from their MAME hard-disk images (`rriders.chd`,
`tokyocop.chd`, `tuningrc.chd`); nothing needs extracting. The loader follows
the cabinet's own start-up to find the game, reads it from the image and keeps
what the game writes (high scores, operator settings) in
`~/.local/share/gaelco-loader/<image name>` - set `GAELCO_SAVE_DIR` to put it
elsewhere.

On ARM (aarch64), use `GaelcoLoader-aarch64.AppImage` the same way. It runs the
32-bit loader with a bundled [box64](https://github.com/ptitSeb/box64) and needs
the host's desktop OpenGL drivers (tested on Qualcomm Adreno with Mesa).

A game already extracted from its image runs as before, by pointing the loader
at its executable:

```
./GaelcoLoader-x86_64.AppImage /path/to/gameport
```

## Force feedback

The cabinets' motors drive the controller: the steering-wheel motor (Tokyo
Cop, Championship Tuning Race) and the handlebar motor and vibrator (Ring
Riders). A wheel with force feedback feels them as a force on its axis; any
other controller rumbles. Set the strength in `gaelco.ini`, 0 to turn it off:

```
[controls]
force_feedback = 100
```

## Screenshots

F12 saves a PNG of what is on screen, filters included, to
`~/Pictures/gaelco-loader`, or to `screenshot_dir` under `[display]` in
`gaelco.ini`.

## Building

The loader and the games are 32-bit, so it builds as i386. It needs the i386
development files of:

- [SDL2](https://www.libsdl.org/)
- X11 and its XFree86-VidMode extension (`libX11`, `libXxf86vm`)
- OpenGL
- [libchdr](https://github.com/rtissera/libchdr), for the CHD images, with
  zlib and zstd

On Debian/Ubuntu, after `dpkg --add-architecture i386`:

```
apt install gcc-multilib g++-multilib cmake pkg-config \
    libsdl2-dev:i386 libx11-dev:i386 libxxf86vm-dev:i386 libgl-dev:i386 \
    zlib1g-dev:i386 libzstd-dev:i386
```

libchdr is not packaged there; build and install it for i386 (see the
`Dockerfile` for the exact commands), then:

```
cmake -S . -B build
cmake --build build
```

Produces `build/gaelco` and `build/gaelco-preload.so`.

### AppImage

```
cmake --build build
scripts/build-app-image        # -> GaelcoLoader.AppImage
BOX64=/path/to/aarch64/box64 scripts/build-app-image aarch64   # -> GaelcoLoader-aarch64.AppImage
```

The aarch64 one needs a box64 built for aarch64 with `-DBOX32=ON`, and the i386
libraries box64 does not run natively (freeglut, libXmu, libchdr, ...).

Or fully reproducibly with Docker (no host dependencies):

```
docker build --target build -t gaelco-loader-build .
cid=$(docker create gaelco-loader-build)
docker cp "$cid:/out/." .
docker rm "$cid"
```

## Releases (CI)

`.github/workflows/release.yml` builds both AppImages in the Docker image on every
push to `master` and publishes it to a rolling `continuous` prerelease. Pushing a
`v*` tag (`git tag v1.0.0 && git push origin v1.0.0`) instead cuts a permanent,
"latest" release with auto-generated notes.
