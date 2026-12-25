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

## Quick start

### Install

Install the latest release bundle for the current user (Linux x86_64, macOS
arm64 or Windows x86_64):

```sh
# Linux and macOS
curl -fsSL https://chest.so/nevermore/install.sh | sh
```

```powershell
# Windows (PowerShell)
irm https://chest.so/nevermore/install.ps1 | iex
```

The installers download the latest bundle, check it against the release's
`SHA256SUMS`, and put `nevermore` on your `PATH`: on Linux under
`~/.local/opt/nevermore`, on macOS as `/Applications/Nevermore.app`, on Windows
under `%LOCALAPPDATA%\Programs\Nevermore`. Re-run the same line to upgrade;
`--uninstall` (or `NEVERMORE_UNINSTALL=1` on Windows) removes the installed
files and leaves your settings untouched.

Portable bundles are also attached to the
[releases](https://github.com/chestso/nevermore/releases) page: extract one
anywhere and run it, with no installer and no MSYS2 or Homebrew. Each bundle
carries a `README-PORTABLE.txt` that says where the two files nevermore writes
live.

**GNU/Linux from source:** the source tarball is on the
[releases](https://github.com/chestso/nevermore/releases) page as well (build
below).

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

## Security

nevermore has **no tool permission mechanism**: its tools (`read_file`,
`write_file`, `edit_file`, `run_command`, `exec_command`, ...) run with your
user's privileges, without per-call approval or a sandbox. A prompt-injected or
mistaken model can read, change or execute anything your user can. If that
matters for your prompts, repositories or keys, run nevermore inside a sandbox —
ideally a microVM with its own kernel rather than a plain container sharing the
host kernel. Free/libre options:

- [Firecracker](https://github.com/firecracker-microvm/firecracker) (Apache-2.0):
  AWS's KVM microVM monitor, the basis of many agent sandboxes.
- [Cloud Hypervisor](https://github.com/cloud-hypervisor/cloud-hypervisor)
  (Apache-2.0 / BSD-3-Clause): a Rust VMM on Linux and a common backend for Kata
  Containers.
- [Kata Containers](https://katacontainers.io/) (Apache-2.0): runs each container
  or pod in its own VM using Firecracker, Cloud Hypervisor or QEMU's `microvm`
  machine (QEMU is GPL-2.0).
- [microsandbox](https://microsandbox.dev/) (Apache-2.0): a local-first microVM
  runtime for AI agents and untrusted code on Linux, macOS and Windows, built on
  [libkrun](https://github.com/containers/libkrun) (Apache-2.0) — the library
  that boots microVMs in-process on KVM or Hypervisor.framework.
- [gVisor](https://gvisor.dev/) (Apache-2.0): a user-space kernel sandbox rather
  than a microVM; lighter than a VM, still a stronger boundary than a plain
  container.

Give the sandbox only the project directory and the credentials the run needs
(not your whole home directory or `~/.ssh`), and decide its network egress
deliberately. Also run nevermore as an ordinary user: never as root/Administrator
or with elevated privileges (`sudo`, an Administrator token, or membership of a
group that grants equivalent access), and use an unprivileged account inside the
sandbox too — privilege only widens what a mistaken or prompt-injected tool call
can damage.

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
