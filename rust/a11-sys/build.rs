// Copyright 2026 The A11 Authors
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

use std::env;
use std::path::PathBuf;

fn main() {
    for var in [
        "A11_SDK_PREFIX",
        "A11_C_API_LIB_DIR",
        "A11_C_API_LIB_NAME",
        "A11_C_API_LINK_KIND",
        "A11_EXTRA_LIB_DIRS",
        "A11_EXTRA_LIBS",
    ] {
        println!("cargo:rerun-if-env-changed={var}");
    }

    let mut search_dirs: Vec<PathBuf> = Vec::new();
    if let Ok(dir) = env::var("A11_C_API_LIB_DIR") {
        if !dir.is_empty() {
            search_dirs.push(PathBuf::from(dir));
        }
    }
    if let Ok(prefix) = env::var("A11_SDK_PREFIX") {
        if !prefix.is_empty() {
            let base = PathBuf::from(prefix);
            for sub in ["lib", "lib64"] {
                let candidate = base.join(sub);
                if candidate.is_dir() {
                    search_dirs.push(candidate);
                }
            }
        }
    }
    if search_dirs.is_empty() {
        if let Ok(manifest) = env::var("CARGO_MANIFEST_DIR") {
            let repo_root = PathBuf::from(manifest).join("..").join("..");
            for rel in [
                "cmake-build-debug/cpp/a11/c_api",
                "cmake-build-release/cpp/a11/c_api",
                "build/cpp/a11/c_api",
            ] {
                let candidate = repo_root.join(rel);
                if candidate.is_dir() {
                    search_dirs.push(candidate);
                    break;
                }
            }
        }
    }

    if let Ok(extra_dirs) = env::var("A11_EXTRA_LIB_DIRS") {
        let sep = if cfg!(windows) { ';' } else { ':' };
        for dir in extra_dirs.split(sep).filter(|s| !s.is_empty()) {
            search_dirs.push(PathBuf::from(dir));
        }
    }

    for dir in &search_dirs {
        println!("cargo:rustc-link-search=native={}", dir.display());
    }

    let lib_name = env::var("A11_C_API_LIB_NAME")
        .ok()
        .filter(|s| !s.is_empty())
        .unwrap_or_else(|| "a11_c_api".to_string());
    let link_kind = env::var("A11_C_API_LINK_KIND")
        .ok()
        .filter(|s| !s.is_empty())
        .unwrap_or_else(|| "static:-bundle".to_string());

    for dir in &search_dirs {
        let archive = dir.join(format!("lib{lib_name}.a"));
        if archive.exists() {
            println!("cargo:rerun-if-changed={}", archive.display());
        }
    }
    println!("cargo:rustc-link-lib={link_kind}={lib_name}");

    if let Ok(extra_libs) = env::var("A11_EXTRA_LIBS") {
        for lib in extra_libs.split(',').filter(|s| !s.is_empty()) {
            println!("cargo:rustc-link-lib={lib}");
        }
    }

    let target_os = env::var("CARGO_CFG_TARGET_OS").unwrap_or_default();
    match target_os.as_str() {
        "macos" => {
            println!("cargo:rustc-link-lib=dylib=c++");
            println!("cargo:rustc-link-lib=dylib=z");
            for framework in [
                "Accelerate",
                "AudioToolbox",
                "AudioUnit",
                "CoreAudio",
                "CoreFoundation",
                "CoreServices",
                "Foundation",
                "Metal",
                "MetalKit",
                "Security",
                "SystemConfiguration",
            ] {
                println!("cargo:rustc-link-lib=framework={framework}");
            }
        }
        "ios" => {
            println!("cargo:rustc-link-lib=dylib=c++");
            println!("cargo:rustc-link-lib=dylib=z");
            for framework in [
                "Accelerate",
                "AudioToolbox",
                "AVFoundation",
                "CoreFoundation",
                "Foundation",
                "Metal",
                "MetalKit",
                "Security",
            ] {
                println!("cargo:rustc-link-lib=framework={framework}");
            }
        }
        "linux" => {
            println!("cargo:rustc-link-lib=dylib=stdc++");
            println!("cargo:rustc-link-lib=dylib=z");
            println!("cargo:rustc-link-lib=dylib=pthread");
            println!("cargo:rustc-link-lib=dylib=dl");
            println!("cargo:rustc-link-lib=dylib=m");
        }
        "android" => {
            println!("cargo:rustc-link-lib=dylib=c++_shared");
            println!("cargo:rustc-link-lib=dylib=z");
            println!("cargo:rustc-link-lib=dylib=log");
            println!("cargo:rustc-link-lib=dylib=android");
            println!("cargo:rustc-link-lib=dylib=m");
        }
        "windows" => {
            for lib in [
                "ws2_32", "crypt32", "secur32", "bcrypt", "iphlpapi", "userenv", "advapi32",
            ] {
                println!("cargo:rustc-link-lib=dylib={lib}");
            }
        }
        _ => {}
    }
}
