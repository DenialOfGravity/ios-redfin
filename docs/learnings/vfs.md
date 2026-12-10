# Learnings: vfs

Hints from working sessions, not verified documentation: each entry says what was seen, on which image, how (evidence) and how sure. Check before relying on one; add `confirmed` or `CONTRADICTED` under it (`pa learn vfs --confirm N` / `--contradict N WHY`) instead of editing it.

### L1 · 2026-12-10 12:11 · MED-08/pi · rtr-0052 (0E1749FA) · observed
Foundation NSDataReadingMappedIfSafe checks fcntl(fd, F_GETPROTECTIONCLASS) and falls back from mmap() to malloc+read() if it returns < 0 (ENOTSUP) or Class A (1). Because sweet_hfs_compat.h undefs CONFIG_PROTECT, hfs_vnop_getattr left va_dataprotect_class unsupported (ENOTSUP), forcing LaunchServices CSStore (5.77 MB) and driverkitd/other mapped files into dirty anonymous internal RAM across 117+ processes. Reporting PROTECTION_CLASS_D (4 = NSFileProtectionNone) in hfs_vnops.c + hfs_attrlist.c restores clean ext=1 file-backed mmap().
Evidence: rtr-0051 vs rtr-0052 (MED-08@c8c187e2): F_GETPROTECTIONCLASS -1(ENOTSUP)->4, MappedIfSafe ext=0 dirty=5.77M->ext=1 dirty=0.00M, lsd 6.17M->2.72M, ThumbnailExtension idle 6.53M->3.80M, driverkitd 0 kills (was killed at 48s every boot), total ns 1 code 7 kills = 0
