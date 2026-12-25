# Images

## Attach

`/image <path>` attaches an image to the next message (repeatable);
`-i <path>` does the same in ask mode. PNG, JPEG and GIF up to 8 MiB are
accepted. The file is read once at attach and frozen into the session, so later
rounds never re-read it. The store also keeps a private 0600 temp copy of the
frozen bytes for the chat's life and names it in the aged-out marker. On a
graphics terminal (kitty, iTerm2/WezTerm, sixel) the image shows right under
the attach line; elsewhere you get a one-line marker.

## Clipboard

On a terminal that speaks the clipboard paste-event protocol (kitty, Ghostty,
portty), the terminal's own paste key attaches an image or pastes files and
text: the bytes come in-band through the terminal, so over SSH it reads the
clipboard of the machine you are sitting at. A terminal that does not answer
the capability probe, tmux, and `terminal_clipboard = off` keep that key as an
ordinary bracketed paste.

`Ctrl+V` or `Alt+V` reads the clipboard through the helper (plain
`Ctrl+Shift+V` stays the terminal's own paste action). Image data is attached
to the next message as `clipboard-<n>.png` (`n` is the image's chat-scoped
number, the `#n` `/image list` prints), exactly like `/image <path>` and armed
for the next submit — `/image paste` does the image-only half and says
`clipboard: no image` when there is none. With no image on the clipboard,
`Ctrl+V` / `Alt+V` paste the clipboard's text through the same path a terminal
paste takes (a copied file list lands as `@` mentions). Wayland needs
`wl-clipboard` (`wl-paste`) and X11 needs `xclip` (or `xsel` for text only);
`osascript`/`pbpaste` on macOS and `powershell` on Windows ship with the OS.
`clipboard_image_cmd` overrides the helper or disables the whole feature with
`off`. These commands read the clipboard of the machine nevermore runs on; over
SSH, use the terminal's paste key. A fetch never blocks a submit; Esc or Ctrl+C
cancels it first, before the running turn. Attach failures and empty clipboards
are transcript notices only — they never reach the session or the next
request.

## Age-out

An image rides the request that introduced it and the next `image_live - 1`
requests. After that it becomes a short frozen text marker such as
`[image shot.png — PNG 800x600, 42.0 KiB — attached earlier, not repeated; call
read_file /tmp/nevermore-tmp-XXXXXX to see it again]`. Calling `read_file` on
that path attaches the picture again for that turn (the path is a private temp
copy of the frozen bytes, removed when the chat ends); tool-read images keep
their `call <tool> again` marker instead. The swap costs one re-bill of the
prompt tail and keeps the cache valid after it.

## Vision flag

Sending an image to a text-only model is only a warning, never a refusal.

## Generated images

Image-output models (marked 🖼 in `/model`) return a picture that renders like
an attachment and is captioned `image #N`. Save one with `/image save [n]
[path]` (default `nevermore-image-<n>.<ext>` in the cwd). Ask mode saves it
automatically and keeps stdout clean. The model cannot save images itself.

See [Configuration](CONFIGURATION.md) for `image_live`,
`clipboard_image_cmd` and `terminal_clipboard`.
