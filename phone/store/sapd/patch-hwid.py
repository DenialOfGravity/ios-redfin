import os
#!/usr/bin/env python3
import pathlib, sys

p = pathlib.Path(os.environ.get('SAPD_SRC', os.path.expanduser('~/redfin-build/work/sapd/OneiOS-sapd'))) / 'tools/sapd/src/signer.rs'
src = p.read_text()

if 'SAP_HARDWARE_ID_FILE' in src:
    print('signer.rs already patched for SAP_HARDWARE_ID_FILE')
    sys.exit(0)

old = '''    pub fn oneios() -> Config {
        Config {
            setup_url: crate::SAP_SETUP_URL.to_string(),
            certificate_url: crate::SAP_CERTIFICATE_URL.to_string(),
            version: crate::SAP_VERSION,
            hardware_id: crate::SAP_HARDWARE_ID.to_vec(),
        }
    }'''

new = '''    pub fn oneios() -> Config {
        let mut hwid = crate::SAP_HARDWARE_ID.to_vec();
        let hex_src = std::env::var("SAP_HARDWARE_ID_FILE")
            .ok()
            .and_then(|path| std::fs::read_to_string(path).ok())
            .or_else(|| std::env::var("SAP_HARDWARE_ID_HEX").ok());
        if let Some(raw) = hex_src {
            let trimmed = raw.trim();
            if trimmed.len() >= 2 && trimmed.len() <= 40 && trimmed.len() % 2 == 0 {
                let mut parsed = Vec::with_capacity(trimmed.len() / 2);
                let mut ok = true;
                let b = trimmed.as_bytes();
                for i in (0..b.len()).step_by(2) {
                    if let (Some(hi), Some(lo)) = ((b[i] as char).to_digit(16), (b[i + 1] as char).to_digit(16)) {
                        parsed.push(((hi << 4) | lo) as u8);
                    } else {
                        ok = false;
                        break;
                    }
                }
                if ok && !parsed.is_empty() && parsed.len() <= 20 {
                    eprintln!("sapd: using custom hardware_id ({} bytes)", parsed.len());
                    hwid = parsed;
                }
            }
        }
        Config {
            setup_url: crate::SAP_SETUP_URL.to_string(),
            certificate_url: crate::SAP_CERTIFICATE_URL.to_string(),
            version: crate::SAP_VERSION,
            hardware_id: hwid,
        }
    }'''

assert old in src, 'target block not found in signer.rs'
p.write_text(src.replace(old, new, 1))
print('Patched signer.rs successfully')
