# xnu: the kernel

- `src/`: the kernel source, the only one (Apple's xnu-8796.141.3 with every port change as a git commit).
  How to change and build it: [src/REDFIN.md](src/REDFIN.md) and [docs/build-and-test.md](../docs/build-and-test.md).
- `patches/`: the patch series `src/` was made from on 2026-11-30, frozen. Never add or edit a .patch file;
  `ctx patch N` reads one. 0001-0081 came from ios-sweet, 0082-0124 from ios-flame (Pixel 4), 0125-0160 from its
  sunfish branch, 0900 onwards are the Pixel 5's. Their notes: [docs/history/](../docs/history/) (`NOTES.md`,
  `HANDOFF.md`, `ios-sweet/`).
