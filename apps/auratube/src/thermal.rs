use std::fs;
use std::path::Path;

pub fn read_soc_temp_c() -> i32 {
    let base = Path::new("/sys/class/thermal");
    let Ok(entries) = fs::read_dir(base) else {
        return 0;
    };

    let mut max_mc = 0i32;
    for entry in entries.flatten() {
        let p = entry.path();
        let name = p.file_name().and_then(|s| s.to_str()).unwrap_or("");
        if !name.starts_with("thermal_zone") {
            continue;
        }
        let Ok(ztype) = fs::read_to_string(p.join("type")) else {
            continue;
        };
        let zt = ztype.trim();
        if zt.starts_with("cpu") || zt.starts_with("gpu") {
            if let Ok(tstr) = fs::read_to_string(p.join("temp")) {
                if let Ok(mc) = tstr.trim().parse::<i32>() {
                    if mc > max_mc && mc < 130_000 {
                        max_mc = mc;
                    }
                }
            }
        }
    }
    max_mc / 1000
}
