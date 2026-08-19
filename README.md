# Docksmith

Docksmith is a simplified Docker-like container build and runtime engine written in C++17.  
It demonstrates:

- **Layered images** (COPY/RUN produce tar-based delta layers)
- **Deterministic caching** (`[CACHE HIT]` / `[CACHE MISS]`)
- **Process isolation** using `chroot`

---

## Features

- Single CLI binary (`docksmith`), no daemon
- Local image store under `~/.docksmith/`
- `Docksmithfile` support for:
  - `FROM`
  - `COPY`
  - `RUN`
  - `WORKDIR`
  - `ENV`
  - `CMD`
- Commands:
  - `docksmith build -t <name:tag> <context> [--no-cache]`
  - `docksmith images`
  - `docksmith rmi <name:tag>`
  - `docksmith run [-e KEY=VALUE ...] <name:tag> [cmd ...]`

---

## Requirements

- Linux environment (recommended: **Ubuntu on WSL2** or native Linux)
- `g++` with C++17 support
- `tar`, `findutils`, `coreutils`, `awk`
- `sudo` for `build` and `run` (required by `chroot`)

Install build tools:

```bash
sudo apt update
sudo apt install -y build-essential tar coreutils findutils
```

---

## Build

```bash
g++ -std=c++17 main.cpp -o docksmith
```

---

## Project layout

```text
~/.docksmith/
  images/   # image manifests (JSON)
  layers/   # layer tar files, named by digest
  cache/    # cache key -> layer metadata
```

---

## Docksmithfile example (sample app)

```dockerfile
FROM alpine:latest
WORKDIR /app
ENV MY_VAR=hello
COPY . /app
RUN touch /app/test.txt
CMD ["/bin/sh"]
```

---

## One-time local base image import (offline-ready)

Docksmith does not pull from registries during build.  
You must have a local base image manifest in `~/.docksmith/images/` first.

If you need a minimal local base (`alpine:latest` alias using busybox), run:

```bash
sudo apt install -y busybox-static
mkdir -p ~/.docksmith/images ~/.docksmith/layers

tmp=$(mktemp -d)
mkdir -p "$tmp/rootfs/bin"
cp /bin/busybox "$tmp/rootfs/bin/busybox"
ln -s /bin/busybox "$tmp/rootfs/bin/sh"
ln -s /bin/busybox "$tmp/rootfs/bin/touch"

tar --mtime='1970-01-01' --sort=name -cf "$tmp/base.tar" -C "$tmp/rootfs" .
h=$(sha256sum "$tmp/base.tar" | awk '{print $1}')
d="sha256:$h"
mv "$tmp/base.tar" "$HOME/.docksmith/layers/$d"
s=$(stat -c%s "$HOME/.docksmith/layers/$d")

cat > "$HOME/.docksmith/images/alpine.json" <<EOF
{
  "name": "alpine",
  "tag": "latest",
  "digest": "sha256:localbusyboxbase",
  "created": "2026-01-01T00:00:00Z",
  "config": { "Env": [], "Cmd": ["/bin/sh"], "WorkingDir": "/" },
  "layers": [{ "digest": "$d", "size": $s, "createdBy": "<local base layer>" }]
}
EOF
```

---

## Quick start

```bash
# from project root
g++ -std=c++17 main.cpp -o docksmith

# cold build
sudo ./docksmith build -t myapp:v1 .

# warm build (should show CACHE HIT)
sudo ./docksmith build -t myapp:v1 .

# list images
sudo ./docksmith images

# run image and override env
sudo ./docksmith run -e MY_VAR=world myapp:v1
```

Inside container:

```sh
pwd
ls -la /app
echo $MY_VAR
exit
```

---

## Command reference

### `build`

```bash
docksmith build -t <name:tag> <context> [--no-cache]
```

- Parses `Docksmithfile`
- Executes `RUN` in isolated rootfs
- Produces/updates image manifest in `~/.docksmith/images`
- `--no-cache` disables cache lookup/write for that build

### `images`

```bash
docksmith images
```

Lists local images with columns: name, tag, short image ID, created.

### `rmi`

```bash
docksmith rmi <name:tag>
```

Removes manifest and layer files referenced by that image.

### `run`

```bash
docksmith run [-e KEY=VALUE ...] <name:tag> [cmd ...]
```

- Assembles rootfs by extracting image layers in order
- Applies image `ENV` and `WORKDIR`
- Applies `-e` overrides
- Uses image `CMD` unless command override is provided

---

## How caching works

For each `COPY`/`RUN`, cache key includes:

- Parent layer digest (or base digest for first layer-producing step)
- Full instruction text
- Current `WORKDIR`
- Current `ENV` state (sorted)
- `COPY` input file hash data

If key + layer file exists -> **`[CACHE HIT]`**  
Otherwise -> execute step, create layer, update cache (**`[CACHE MISS]`**).

---

## Troubleshooting

### `Error: chroot failed: Operation not permitted`
Run with `sudo` (required for isolation):

```bash
sudo ./docksmith build -t myapp:v1 .
sudo ./docksmith run myapp:v1
```

### `Error: Base image not found: <name>:<tag>`
Import/create that base image manifest first in `~/.docksmith/images`.

### `RUN requires /bin/sh in the base image filesystem`
Your base image rootfs is missing `/bin/sh`.  
Use a base layer that includes a shell (example above uses busybox).

### Permission issues in `~/.docksmith`

```bash
sudo chown -R $USER:$USER ~/.docksmith
```

---

## Notes

- This project is intentionally educational and not a production container runtime.
- Out of scope: networking, cgroups, namespaces orchestration, registry pulls, detached containers.
