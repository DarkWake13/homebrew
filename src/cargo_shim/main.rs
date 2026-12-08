use std::env;
use std::path::{Path, PathBuf};
use std::process::{self, Command};

fn locate_runner() -> Option<PathBuf> {
    if let Ok(cur) = env::current_exe() {
        if let Some(dir) = cur.parent() {
            let beside = dir.join("xbsx_run.exe");
            if beside.exists() {
                return Some(beside);
            }
            if let Some(root) = dir.parent().and_then(|p| p.parent()) {
                for cfg in ["Release", "Debug"] {
                    let cand = root.join("build").join(cfg).join("xbsx_run.exe");
                    if cand.exists() {
                        return Some(cand);
                    }
                }
            }
        }
    }

    let manifest = Path::new(env!("CARGO_MANIFEST_DIR"));
    for cfg in ["Release", "Debug"] {
        let cand = manifest.join("build").join(cfg).join("xbsx_run.exe");
        if cand.exists() {
            return Some(cand);
        }
    }

    None
}

fn main() {
    let Some(runner) = locate_runner() else {
        eprintln!(
            "[victory/homebrew shim] xbsx_run.exe not found. \
             Build CMake Release target (`cmake -B build -S src && \
             cmake --build build --config Release --target xbsx_run`)."
        );
        process::exit(1);
    };

    let args: Vec<_> = env::args_os().skip(1).collect();
    match Command::new(&runner).args(&args).status() {
        Ok(st) => process::exit(st.code().unwrap_or(1)),
        Err(err) => {
            eprintln!(
                "[victory/homebrew shim] failed to launch {}: {}",
                runner.display(),
                err
            );
            process::exit(1);
        }
    }
}
