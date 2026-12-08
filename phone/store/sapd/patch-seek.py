import os
#!/usr/bin/env python3
p_xar = os.path.join(os.environ.get('SAPD_SRC', os.path.expanduser('~/redfin-build/work/sapd/OneiOS-sapd')), 'tools/sapd/src/xar.rs')
s = open(p_xar).read()
if 'pub fn open_file_at' not in s:
    old = (
        "    pub fn open_file(&mut self, file: &XarFile) -> io::Result<impl Read + '_> {\n"
        "        // XAR heap offsets are used as-is relative to the heap start.\n"
        "        let abs = self.heap_start + file.offset;\n"
        "        self.source.seek(SeekFrom::Start(abs))?;\n"
        "        Ok(self.source.by_ref().take(file.length))\n"
        "    }"
    )
    new = old + (
        "\n\n    pub fn open_file_at(&mut self, file: &XarFile, skip: u64) -> io::Result<impl Read + '_> {\n"
        "        let abs = self.heap_start + file.offset + skip;\n"
        "        self.source.seek(SeekFrom::Start(abs))?;\n"
        "        Ok(self.source.by_ref().take(file.length.saturating_sub(skip)))\n"
        "    }"
    )
    assert old in s, 'open_file not found'
    open(p_xar, 'w').write(s.replace(old, new, 1))

p_ass = os.path.join(os.environ.get('SAPD_SRC', os.path.expanduser('~/redfin-build/work/sapd/OneiOS-sapd')), 'tools/sapd/src/assets.rs')
a = open(p_ass).read()
if 'open_file_at' not in a:
    old_a = (
        '    let mut raw = xar.open_file(&payload).context("open update payload")?;\n\n'
        '    // The filesystem stream starts mid-payload; the reference prepends the\n'
        '    // bzip2 magic that the stream at that offset lacks.\n'
        '    let mut seeker = PayloadSeek::new(&mut raw);\n'
        '    seeker.skip(PAYLOAD_BZ_OFFSET)?;'
    )
    new_a = (
        '    let mut raw = xar.open_file_at(&payload, PAYLOAD_BZ_OFFSET).context("open update payload")?;\n\n'
        '    // The filesystem stream starts mid-payload; the reference prepends the\n'
        '    // bzip2 magic that the stream at that offset lacks.\n'
        '    let seeker = PayloadSeek::new(&mut raw);'
    )
    assert old_a in a, 'open_file call not found'
    open(p_ass, 'w').write(a.replace(old_a, new_a, 1))
print('Patched xar.rs + assets.rs OK')
