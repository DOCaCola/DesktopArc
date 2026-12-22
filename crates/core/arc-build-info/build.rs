// SPDX-License-Identifier: MPL-2.0

// Records the commit of the git checkout that DesktopArc builds from, and
// whether tracked files differ from it.

use std::path::Path;
use std::process::Command;

fn main() {
    let workspace = Path::new(env!("CARGO_MANIFEST_DIR")).join("../../..");
    let commit = git(&workspace, &["rev-parse", "--short=7", "HEAD"]);
    // Without the option, git status rewrites the index of the checkout.
    let changes = git(&workspace, &["--no-optional-locks", "status", "--porcelain", "--untracked-files=no"]);
    let commit = if changes.is_empty() { commit } else { format!("{commit}, modified") };
    println!("cargo:rustc-env=ARC_BUILD_COMMIT={commit}");

    // The reflog of this checkout changes on every commit, checkout, and reset.
    // Edits to tracked files show in the Rust sources and manifests.
    let git_dir = git(&workspace, &["rev-parse", "--absolute-git-dir"]);
    let git_paths = [Path::new(&git_dir).join("HEAD"), Path::new(&git_dir).join("logs/HEAD")];
    let source_paths = ["crates", "services", "Cargo.toml", "Cargo.lock"].map(|path| workspace.join(path));
    for path in git_paths.iter().chain(&source_paths) {
        println!("cargo:rerun-if-changed={}", path.display());
    }
}

fn git(directory: &Path, args: &[&str]) -> String {
    let output = Command::new("git")
        .arg("-C")
        .arg(directory)
        .args(args)
        .output()
        .expect("git to run, because DesktopArc builds from a git checkout");
    assert!(output.status.success(), "git {} failed: {}", args.join(" "), String::from_utf8_lossy(&output.stderr));
    String::from_utf8(output.stdout).expect("git output to be UTF-8").trim().to_string()
}
