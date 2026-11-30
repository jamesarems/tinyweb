# tinyweb

A minimal static file server written in C. It serves files from a directory
over HTTP/1.1 and is packaged as a ~34 KB container image that contains
nothing but the server binary and your content.

The implementation is a single translation unit with no third-party
dependencies, no dynamic loader, and no runtime to initialise.

## Features

- **~34 KB image** — `FROM scratch`, one static binary, no shell or package manager
- **No runtime dependencies** — statically linked against musl and stripped
- **nginx-style configuration** — a deliberate subset, strictly validated
- **HTTP/1.1** — persistent connections, `ETag`/`Last-Modified`, conditional `304`
- **Efficient transfer** — `sendfile(2)` on Linux, a `pread` loop elsewhere
- **Pre-forked workers** — `worker_processes` share a listening socket; the
  parent reaps and respawns them
- **Path confinement** — percent-decoding, traversal rejection and
  `realpath()` verification against the configured root
- **No heap allocation** — fixed buffers throughout the request path

## Quick start

```sh
docker build -t tinyweb .
docker run --rm -p 8080:8080 tinyweb
```

Open <http://localhost:8080>.

To serve your own content and configuration:

```sh
docker run --rm -p 8080:8080 \
  -v "$PWD/www:/var/www:ro" \
  -v "$PWD/conf/tinyweb.conf:/etc/tinyweb/tinyweb.conf:ro" \
  tinyweb
```

## Configuration

Configuration is nginx-shaped and intentionally limited. Parsing is strict:
an unknown directive is a startup error with a line number, so a typo cannot
silently change behaviour.

```nginx
worker_processes 2;

server {
    listen      8080;
    server_name _;
    root        /var/www;
    index       index.html;

    error_page  404 /404.html;

    location /assets/ {
        root /var/www;
    }
}
```

| Directive | Scope | Description |
|---|---|---|
| `worker_processes N;` | top level | number of forked workers (1–64) |
| `listen PORT;` | server | port to bind on all interfaces (default `8080`) |
| `server_name NAME;` | server | accepted and stored; not used for routing |
| `root PATH;` | server, location | directory that request paths resolve under |
| `index FILE;` | server | file served for a directory request (default `index.html`) |
| `error_page CODE PATH;` | server | serve `PATH` as the body for a status code |
| `location PREFIX { ... }` | server | longest-prefix match; accepts `root` |

All roots are canonicalised at startup, so an invalid path fails immediately
rather than at request time. A relative `root` is resolved against the working
directory.

## Command line

| Invocation | Behaviour |
|---|---|
| `tinyweb [config]` | run the server (default `/etc/tinyweb/tinyweb.conf`) |
| `tinyweb --healthcheck [config]` | connect to `127.0.0.1:<listen>`, exit `0` on a `2xx` |
| `tinyweb --version` | print the version and exit |
| `tinyweb --help` | print usage and exit |

## Development

```sh
make            # native build, for local testing
make run        # serve ./www on :8080
make static     # static binary; requires a musl toolchain
make macos      # universal arm64 + x86_64 binary; requires Apple clang
```

Static linking requires musl and does not work on macOS, which ships no static
libc. The shippable Linux binary is therefore produced by the Docker build
stage, not on the host; the macOS artifact links the system `libSystem`, as
every macOS binary does.

The version reported by `--version` is compiled in and defaults to `1.0`.
Override it with `make static VERSION=1.2.3`.

The project has no test framework. Behaviour is verified against a running
instance; CI runs the same checks against the built artifacts:

```sh
make run &
curl -si  localhost:8080/                                  # 200 and headers
curl -s -o /dev/null -w '%{http_code}\n' localhost:8080/nope    # 404
curl -s -o /dev/null -w '%{http_code}\n' localhost:8080/assets  # 301
curl -si -X PUT localhost:8080/                            # 405 and Allow
curl -s -o /dev/null -w '%{http_code}\n' --path-as-is \
     'localhost:8080/%2e%2e%2fetc/passwd'                  # 403
```

Conditional requests can be checked by replaying the `ETag` from
`curl -sI` as an `If-None-Match` header, which must return `304`.

## Releases

Releases are built by GitHub Actions and published when a tag matching
`v<major>.<minor>.<patch>` is pushed — for example `v1.0.0`. Tags in any other
format do not produce a release.

| Platform | Artifact | Linking |
|---|---|---|
| Linux x86-64 | `tinyweb-linux-amd64` | static, musl |
| Linux arm64 | `tinyweb-linux-arm64` | static, musl |
| macOS Intel + Apple silicon | `tinyweb-macos-universal` | universal binary, system `libSystem` |

Each release also carries `SHA256SUMS`:

```sh
shasum -a 256 -c SHA256SUMS
```

The tag is compiled into the binary, so `tinyweb --version` reports the
release it came from.

## Image size

| Component | Size |
|---|---|
| `tinyweb` binary | 30,576 B |
| `www/` | ~3.3 KB |
| **Image** | **~34 KB** (~22 KB compressed) |

The runtime stage is `scratch`, so the image is the binary, the configuration
and the content. Approximately 158 MB of build tooling exists only in the
build stage and never reaches the published image.

Most of the reduction comes from not linking code the server never calls:

- size-oriented compilation (`-Os`, `-no-pie`, `--gc-sections`, no unwind
  tables, no build ID)
- no `malloc` — the configuration is read into a static buffer
- no `strerror` table — a small `errno` switch instead
- no `strftime`/timezone support — a compact UTC converter
- no libc `printf` — the binary provides its own `snprintf` for the
  conversions it uses, which removes `printf_core`, `fmt_fp` and `vfprintf`

Binary packing was evaluated and rejected: the compressed image is slightly
larger with it, and it adds decompression to every start.

## Security

- Request targets are percent-decoded; NUL bytes, control characters and `..`
  segments are rejected before the filesystem is touched.
- Resolved paths are canonicalised and must remain inside the configured root,
  which also prevents symlink escapes.
- The container runs as UID 65534 and requires no capabilities at runtime.
- TLS is out of scope by design. Terminate TLS at a reverse proxy if the
  service is exposed beyond a trusted network.

## Limitations

- HTTP only: no TLS, compression, range requests, directory listings or CGI.
- Configuration is read once at startup; restart the process to apply changes.
- Compile-time limits: 4 server blocks, 16 locations per server, 64 workers,
  8 KB of request headers, 100 requests per connection.
- A single host; there is no clustering or shared state.

## License

Apache License 2.0. See [LICENSE](LICENSE).
