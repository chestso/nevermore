# nevermore

**Homepage:** <https://chest.so/nevermore/>

An interactive coding agent in pure C.

nevermore chats with AI models from a terminal. Its agent loop can read, edit
and search files, run commands, fetch a URL as readable text, and search the
web through a local SearXNG instance. It is a first-class citizen of the
[portty](https://github.com/chestso/portty) terminal (kitty keyboard protocol,
sixel image attach) and degrades gracefully elsewhere.

- **Providers:** Ollama (`ollama:local`, `ollama:cloud`),
  OpenRouter, OpenCode (`opencode:go`, `opencode:zen`). The colon keeps the
  service and its endpoint tier distinct.
- **Transport:** hand-rolled HTTP/1.1 + SSE with the OS's own TLS, keeping
  dependencies minimal.
- **Tools:** file read/write/edit, shell commands, long-running jobs, web
  search, URL fetch, skills.
- **Vision:** attach images to a prompt; image-output models render in the
  terminal.

> **Status:** pre-alpha. There is no backwards-compatibility constraint.

## Quick start

### Install

**macOS (Apple Silicon) and Windows (x86_64):** download the portable ZIP from
the [releases](https://github.com/chestso/nevermore/releases) page and extract it
anywhere. There is no installer and no MSYS2 or Homebrew. On macOS the ZIP
carries `Nevermore.app`; run it from a terminal:
`Nevermore.app/Contents/MacOS/nevermore`. On Windows, run `nevermore.exe`.
Each ZIP carries a `README-PORTABLE.txt` that says where the two files
nevermore writes live.

**GNU/Linux:** build from the source tarball on the
[releases](https://github.com/chestso/nevermore/releases) page (below).

### Build

From the source tarball, `configure` is already generated. From a git checkout,
run `./autogen.sh` first (it needs autoconf and automake).

```sh
./autogen.sh                         # git checkout only
mkdir -p build && cd build
# PKG_CONFIG_PATH: wherever nacre was installed (here, under ~/.local)
PKG_CONFIG_PATH="$HOME/.local/lib/pkgconfig:$HOME/.local/lib64/pkgconfig" \
    ../configure --prefix="$HOME/.local"
make -j$(nproc)
make check
make install
```

Dependencies:

- **[nacre](https://chest.so/nacre/)** (required): TUI runtime, text input, styles.
  A separate project, not vendored. Build and install it first; `configure`
  finds it through pkg-config.
- **TLS** (optional, per OS): Schannel on Windows, Secure Transport on macOS,
  mbedTLS (>= 2.28) or OpenSSL on Linux. `--with-tls=none` builds a
  plain-HTTP-only client, which is fine for a local Ollama daemon.
- **stb** (image transcoding): single-file headers fetched into
  `third_party/stb/` by the first `configure` of a git checkout (pinned commit,
  needs network, never committed); the source tarball already includes them. By
  Sean Barrett, public domain.

### Usage

```sh
nevermore                            # interactive chat
nevermore ask "explain this repo"    # one-shot
nevermore models                     # provider model catalog
nevermore -p opencode:go -m glm-5.3  # one run, ignoring the saved config
nevermore -i shot.png "what is wrong in this screenshot?"
```

`ask` and `models` are subcommands and must come **first**; a bare prompt is ask
mode. API keys, the chat screen, mentions, shell mode, slash commands and the
session are covered in [Using nevermore](docs/USAGE.md).

## Documentation

- [docs/USAGE.md](docs/USAGE.md): command line, API keys, the chat screen,
  `@` mentions, `!` shell mode, slash commands, sessions, long-running commands
- [docs/CONFIGURATION.md](docs/CONFIGURATION.md): settings, environment knobs,
  routing, tier, price, reasoning echo
- [docs/SKILLS.md](docs/SKILLS.md): Agent Skills discovery and `load_skill`
- [docs/IMAGES.md](docs/IMAGES.md): image attach, clipboard, age-out, generated
  images
- [ARCHITECTURE.md](ARCHITECTURE.md): what each module is, why it is shaped that
  way, and the principles behind it
- [CONTRIBUTING.md](CONTRIBUTING.md): gates, test conventions, CI, and traps
- [docs/PORTTY.md](docs/PORTTY.md): the terminal-feature matrix
- Provider API notes (live-probed wire behavior): [Ollama Cloud](docs/OLLAMA-CLOUD-API.md),
  [OpenCode](docs/OPENCODE-API.md),
  [OpenRouter](docs/OPENROUTER-API.md)

## License

MIT, see COPYING.
