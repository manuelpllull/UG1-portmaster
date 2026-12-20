# Releasing NFSUG1 for PortMaster

The game's code is generated from the player's own `Speed.exe` (`tools/recompiler/generate.py`), and no game file is in
the repository. So GitHub cannot build the binary, and a release is built on the maintainer's machine; GitHub checks
what comes out.

## The pipeline

| Stage | Where | What it does |
| --- | --- | --- |
| CI (`.github/workflows/ci.yml`) | GitHub, every push and pull request | Compiles the Python tools, runs `bash -n` on the launcher, checks the package sources (`release.py check`), and compiles every runtime source that needs no game files for armhf in the build image |
| Build (`release.py build`) | the maintainer's machine, Docker | Builds the armhf binary with `NFSU_EMBED_EXE=OFF` in `build-release/`, strips it, packages `dist/nfsug1.zip` and `dist/nfsug1.zip.sha256`, and verifies them |
| Publish (`release.py publish`) | the maintainer's machine, `gh` | Creates the draft release `v<NFSU_VERSION>` with the zip, the checksum and notes from the git log |
| Verify (`.github/workflows/release.yml`) | GitHub, when the release is published | Downloads the assets and runs `release.py verify`; if it fails, the release goes back to draft |

`release.py verify` checks that the zip has the launcher (LF line endings, executable), a 32-bit ARM `nfsu.armhf`,
`glyphs.bin`, `nfsu.cfg`, `port.json`, `gameinfo.xml` and the README; that `port.json` and `gameinfo.xml` parse; that
the zip holds no game files; that it is under 90 MB; that the checksum file matches; and that **the binary does not
embed `Speed.exe`**.

## Making a release

1. Set `NFSU_VERSION` in `cmake/linux.cmake`, commit, and push `main`.
2. Generate the game code from your no-DVD US 1.4 `Speed.exe` if `src/nfsu/generated/` is empty:
   `python tools/recompiler/generate.py --binaries <folder with Speed.exe> --out src/nfsu/generated`.
3. `python tools/release.py build` (the first run also builds the Docker image, about 15 minutes).
4. Try `dist/nfsug1.zip` on a device.
5. `gh auth login` once, then `python tools/release.py publish`. It refuses a zip that does not verify, and a working
   tree with uncommitted changes (`--allow-dirty` overrides).
6. Read the draft on GitHub and publish it. The verify workflow runs at once.

## Why the release has no embedded executable

`NFSU_EMBED_EXE=ON` copies the `Speed.exe` the code was generated from into the binary, so the game also runs from a
copy-protected retail executable. Such a binary contains EA's executable: it is for the builder's own use and is never
published. The release build turns it off, and the verify step looks for the PE stub text
("This program cannot be run in DOS mode") that only an embedded executable puts in the binary.

A release therefore needs the player's executable to be a no-DVD 1.4 `Speed.exe`.
