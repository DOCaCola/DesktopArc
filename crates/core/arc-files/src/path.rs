// SPDX-License-Identifier: MPL-2.0

//! The path rules of design document 16. Both sides apply the Windows rules,
//! so a transfer behaves the same whichever platform receives it.

/// Why a transfer path is refused.
#[derive(Debug, thiserror::Error, PartialEq, Eq)]
pub enum PathError {
    #[error("the path is empty")]
    Empty,
    #[error("\"{0}\" has an empty part, or a part that is . or ..")]
    BadPart(String),
    #[error("\"{0}\" contains a character that Windows does not allow in names")]
    ForbiddenCharacter(String),
    #[error("\"{0}\" ends in a dot or a space, which Windows does not allow")]
    BadEnding(String),
    #[error("\"{0}\" is a name that Windows reserves for devices")]
    Reserved(String),
    #[error("\"{0}\" is longer than 255 characters")]
    TooLong(String),
}

/// Names Windows reserves for devices, also with an extension such as NUL.txt.
const RESERVED: [&str; 22] = [
    "CON", "PRN", "AUX", "NUL", "COM1", "COM2", "COM3", "COM4", "COM5", "COM6", "COM7", "COM8", "COM9", "LPT1", "LPT2",
    "LPT3", "LPT4", "LPT5", "LPT6", "LPT7", "LPT8", "LPT9",
];

/// Splits a transfer path into its names after checking each of them. The
/// path is relative and uses forward slashes, so absolute paths, drive
/// letters, and backslashes fail the check.
pub fn check_path(path: &str) -> Result<Vec<&str>, PathError> {
    if path.is_empty() {
        return Err(PathError::Empty);
    }
    path.split('/').map(check_name).collect()
}

/// Checks one file or folder name.
pub fn check_name(name: &str) -> Result<&str, PathError> {
    if name.is_empty() || name == "." || name == ".." {
        return Err(PathError::BadPart(name.to_string()));
    }
    if name.chars().any(|character| character < ' ' || "\\/:*?\"<>|".contains(character)) {
        return Err(PathError::ForbiddenCharacter(name.to_string()));
    }
    if name.ends_with('.') || name.ends_with(' ') {
        return Err(PathError::BadEnding(name.to_string()));
    }
    let stem = name.split('.').next().expect("split yields one part at least").trim_end();
    if RESERVED.iter().any(|reserved| stem.eq_ignore_ascii_case(reserved)) {
        return Err(PathError::Reserved(name.to_string()));
    }
    if name.encode_utf16().count() > 255 {
        return Err(PathError::TooLong(name.to_string()));
    }
    Ok(name)
}

/// The name itself for 1, and the name with the number before its
/// extension for higher numbers, such as Report (2).pdf or Photos (3).
pub fn numbered_name(name: &str, number: u32) -> String {
    if number == 1 {
        return name.to_string();
    }
    match name.rfind('.').filter(|&dot| dot > 0) {
        Some(dot) => format!("{} ({number}){}", &name[..dot], &name[dot..]),
        None => format!("{name} ({number})"),
    }
}

/// A name that Windows takes, for a sender whose own file system allows
/// more. Forbidden characters such as the colon of Mac names become
/// underscores, trailing dots and spaces go, and a reserved name such as
/// CON gets an underscore. Names above 255 characters stay too long.
pub fn portable_name(name: &str) -> String {
    let replaced: String = name
        .chars()
        .map(|character| if character < ' ' || "\\/:*?\"<>|".contains(character) { '_' } else { character })
        .collect();
    let trimmed = replaced.trim_end_matches(['.', ' ']);
    let mut portable = if trimmed.is_empty() { "_".to_string() } else { trimmed.to_string() };
    let stem = portable.split('.').next().expect("split yields one part at least").trim_end();
    if RESERVED.iter().any(|reserved| stem.eq_ignore_ascii_case(reserved)) {
        let stem_length = stem.len();
        portable.insert(stem_length, '_');
    }
    portable
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn relative_paths_with_ordinary_names_pass() {
        assert_eq!(check_path("Photos/2026/IMG 0001.HEIC"), Ok(vec!["Photos", "2026", "IMG 0001.HEIC"]));
        assert_eq!(check_path(".hidden"), Ok(vec![".hidden"]));
    }

    #[test]
    fn paths_that_leave_the_folder_fail() {
        assert_eq!(check_path("/etc/passwd"), Err(PathError::BadPart(String::new())));
        assert_eq!(check_path("a/../../b"), Err(PathError::BadPart("..".into())));
        assert_eq!(check_path("C:/Windows"), Err(PathError::ForbiddenCharacter("C:".into())));
        assert_eq!(check_path("a\\b"), Err(PathError::ForbiddenCharacter("a\\b".into())));
        assert_eq!(check_path("a//b"), Err(PathError::BadPart(String::new())));
        assert_eq!(check_path(""), Err(PathError::Empty));
    }

    #[test]
    fn names_windows_refuses_fail() {
        assert_eq!(check_name("nul.txt"), Err(PathError::Reserved("nul.txt".into())));
        assert_eq!(check_name("COM1"), Err(PathError::Reserved("COM1".into())));
        assert_eq!(check_name("report."), Err(PathError::BadEnding("report.".into())));
        assert_eq!(check_name("a\u{7}b"), Err(PathError::ForbiddenCharacter("a\u{7}b".into())));
        assert!(check_name(&"x".repeat(256)).is_err());
        assert_eq!(check_name("CONSOLE.log"), Ok("CONSOLE.log"));
    }

    #[test]
    fn portable_names_pass_the_check() {
        assert_eq!(portable_name("Notes: 12/11?"), "Notes_ 12_11_");
        assert_eq!(portable_name("draft. "), "draft");
        assert_eq!(portable_name("..."), "_");
        assert_eq!(portable_name("con.txt"), "con_.txt");
        assert_eq!(portable_name("Aux"), "Aux_");
        assert_eq!(portable_name("Report.pdf"), "Report.pdf");
        for name in ["Notes: 12/11?", "draft. ", "...", "con.txt", "a\u{7}b", "LPT1 .txt"] {
            assert!(check_name(&portable_name(name)).is_ok(), "{name}");
        }
    }
}
