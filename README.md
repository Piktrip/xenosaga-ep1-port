# Xenosaga Episode I – PC port (source)

> **This is not the Xenosaga Episode I decompilation.** It is a native PC port
> built **on top of** the decompilation by **[OpokXeno](https://github.com/OpokXeno)**
> and its contributors: **https://github.com/OpokXeno/xsg-i-decomp**.
> All credit for the decompiled game code goes to them. Please send
> decompilation questions and contributions there, not here.

The history of this repository is the decompilation's own history (unchanged,
with its original authors), followed by one commit that adds the PC port:
`pc/` (the PC layer: renderer, audio, input, movies, Event Theatre, launcher),
`xmod/` (options such as difficulty and battle speed) and small hooks in
`src/`. `git diff 6e222e2` shows everything the port adds.

The decompilation's original README is kept as [README-decomp.md](README-decomp.md).
The port's own documentation is in [pc/README.md](pc/README.md).

**No game data is included.** You need your own legally obtained NTSC-U disc;
the parts of the game the port needs are read from it at start-up.

**Built with AI.** The port was written with AI assistance (Claude, by
Anthropic, through Claude Code). The decompilation is also developed with AI
assistance.

Ready-to-play Linux builds (one launcher for Episode I and II) are at
https://github.com/xenosagaport/xenosaga-trilogy-port.

Xenosaga is a trademark of Bandai Namco Entertainment; the games' rights
belong to their owners. This is an unofficial fan project.
