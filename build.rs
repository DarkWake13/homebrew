use std::env;
use std::fs;
use std::path::{Path, PathBuf};
use std::process::Command;

fn find_cmake() -> PathBuf {
    if let Ok(status) = Command::new("cmake").arg("--version").output() {
        if status.status.success() {
            return PathBuf::from("cmake");
        }
    }

    let mut candidates = vec![
        PathBuf::from(r"C:\Program Files\CMake\bin\cmake.exe"),
        PathBuf::from(r"C:\Program Files (x86)\CMake\bin\cmake.exe"),
    ];
    if let Ok(local_app) = env::var("LOCALAPPDATA") {
        candidates.push(PathBuf::from(local_app).join(r"Programs\CMake\bin\cmake.exe"));
    }
    for vs_root in [
        r"C:\Program Files\Microsoft Visual Studio\2022",
        r"C:\Program Files\Microsoft Visual Studio\18",
        r"C:\Program Files (x86)\Microsoft Visual Studio\2022",
    ] {
        for edition in ["Community", "BuildTools", "Professional", "Enterprise"] {
            candidates.push(
                Path::new(vs_root)
                    .join(edition)
                    .join(r"Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe"),
            );
        }
    }

    for p in candidates {
        if p.exists() {
            return p;
        }
    }

    panic!(
        "CMake was not found. Install CMake + Visual Studio C++ Build Tools \
         (`winget install Kitware.CMake`) and rebuild."
    );
}

fn main() {
    let manifest_dir = PathBuf::from(env::var("CARGO_MANIFEST_DIR").unwrap());
    let src_dir = manifest_dir.join("src");
    let build_dir = manifest_dir.join("build");
    let profile = env::var("PROFILE").unwrap_or_else(|_| "release".to_string());
    let cmake_cfg = if profile.eq_ignore_ascii_case("debug") {
        "Debug"
    } else {
        "Release"
    };

    println!("cargo:rerun-if-changed=src/CMakeLists.txt");
    println!("cargo:rerun-if-changed=src/runner/xbsx_run.cpp");
    println!("cargo:rerun-if-changed=src/platform");
    println!("cargo:rerun-if-changed=src/loader");
    println!("cargo:rerun-if-changed=src/graphics");
    println!("cargo:rerun-if-changed=src/shaders");
    println!("cargo:rerun-if-changed=src/memory");
    println!("cargo:rerun-if-changed=src/vfs");
    println!("cargo:rerun-if-changed=src/observability");

    let cmake = find_cmake();

    let cfg_status = Command::new(&cmake)
        .arg("-B")
        .arg(&build_dir)
        .arg("-S")
        .arg(&src_dir)
        .status()
        .expect("failed to invoke cmake configure");
    assert!(cfg_status.success(), "cmake configure failed");

    let build_status = Command::new(&cmake)
        .arg("--build")
        .arg(&build_dir)
        .arg("--config")
        .arg(cmake_cfg)
        .arg("--target")
        .arg("xbsx_run")
        .status()
        .expect("failed to invoke cmake --build");
    assert!(build_status.success(), "cmake build --target xbsx_run failed");

    let built_exe = build_dir.join(cmake_cfg).join("xbsx_run.exe");
    assert!(
        built_exe.exists(),
        "expected built binary at {}",
        built_exe.display()
    );

    if let Ok(out_dir) = env::var("OUT_DIR") {
        // OUT_DIR = target/<profile>/build/<pkg>-<hash>/out -> go up 3 levels to target/<profile>
        if let Some(target_profile_dir) = Path::new(&out_dir)
            .ancestors()
            .nth(3)
        {
            let dst = target_profile_dir.join("xbsx_run.exe");
            let _ = fs::copy(&built_exe, &dst);
        }
    }
}
