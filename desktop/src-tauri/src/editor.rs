use serde::Serialize;
use std::path::{Path, PathBuf};
use std::process::{Command, Stdio};

#[derive(Debug, Clone, Serialize)]
pub(crate) struct EditorInfo {
    pub id: String,
    pub label: String,
    pub binary: String,
    pub available: bool,
}

struct EditorSpec {
    id: &'static str,
    label: &'static str,
    binary: &'static str,
}

const EDITOR_ALLOWLIST: &[EditorSpec] = &[
    EditorSpec { id: "code", label: "VS Code", binary: "code" },
    EditorSpec { id: "cursor", label: "Cursor", binary: "cursor" },
    EditorSpec { id: "zed", label: "Zed", binary: "zed" },
    EditorSpec { id: "codium", label: "VSCodium", binary: "codium" },
    EditorSpec { id: "subl", label: "Sublime Text", binary: "subl" },
    EditorSpec { id: "idea", label: "IntelliJ IDEA", binary: "idea" },
    EditorSpec { id: "clion", label: "CLion", binary: "clion" },
    EditorSpec { id: "goland", label: "GoLand", binary: "goland" },
    EditorSpec { id: "webstorm", label: "WebStorm", binary: "webstorm" },
    EditorSpec { id: "file-manager", label: "File Manager", binary: "xdg-open" },
    EditorSpec { id: "xdg-open", label: "System Default", binary: "xdg-open" },
];

fn find_spec(id: &str) -> Option<&'static EditorSpec> {
    EDITOR_ALLOWLIST.iter().find(|s| s.id == id)
}

/// Windows has no POSIX mode bits: any regular file in PATH is launchable.
#[cfg(unix)]
fn is_executable_file(p: &Path) -> bool {
    use std::os::unix::fs::PermissionsExt;
    std::fs::metadata(p)
        .map(|m| m.is_file() && (m.permissions().mode() & 0o111) != 0)
        .unwrap_or(false)
}

#[cfg(not(unix))]
fn is_executable_file(p: &Path) -> bool {
    std::fs::metadata(p).map(|m| m.is_file()).unwrap_or(false)
}

fn resolve_in_path(bin: &str) -> Option<PathBuf> {
    if bin.contains('/') {
        let p = PathBuf::from(bin);
        return if is_executable_file(&p) { Some(p) } else { None };
    }
    let path_var = std::env::var_os("PATH")?;
    for dir in std::env::split_paths(&path_var) {
        let candidate = dir.join(bin);
        if is_executable_file(&candidate) {
            return Some(candidate);
        }
    }
    None
}

pub(crate) fn build_editor_args(
    editor_id: &str,
    target: &Path,
    line: Option<u32>,
    col: Option<u32>,
) -> Result<(String, Vec<String>), String> {
    let spec = find_spec(editor_id)
        .ok_or_else(|| format!("Unsupported editor '{editor_id}'"))?;
    let is_file = target.is_file();
    let path_str = target.to_string_lossy().into_owned();
    let with_loc = || -> String {
        match (line, col) {
            (Some(l), Some(c)) if l > 0 && c > 0 => format!("{path_str}:{l}:{c}"),
            (Some(l), _) if l > 0 => format!("{path_str}:{l}"),
            _ => path_str.clone(),
        }
    };

    let args = match spec.id {
        "code" | "cursor" | "codium" => {
            if is_file && line.unwrap_or(0) > 0 {
                vec!["--goto".to_string(), with_loc()]
            } else {
                vec![path_str]
            }
        }
        "zed" | "subl" => {
            if is_file && line.unwrap_or(0) > 0 {
                vec![with_loc()]
            } else {
                vec![path_str]
            }
        }
        "idea" | "clion" | "goland" | "webstorm" => {
            if is_file && line.unwrap_or(0) > 0 {
                vec!["--line".to_string(), line.unwrap().to_string(), path_str]
            } else {
                vec![path_str]
            }
        }
        "file-manager" => {
            let dir = if is_file {
                target.parent().unwrap_or(target).to_string_lossy().into_owned()
            } else {
                path_str
            };
            vec![dir]
        }
        "xdg-open" => vec![path_str],
        _ => return Err(format!("Unsupported editor '{editor_id}'")),
    };
    Ok((spec.binary.to_string(), args))
}

#[tauri::command]
pub(crate) fn list_available_editors() -> Vec<EditorInfo> {
    EDITOR_ALLOWLIST
        .iter()
        .map(|s| EditorInfo {
            id: s.id.to_string(),
            label: s.label.to_string(),
            binary: s.binary.to_string(),
            available: resolve_in_path(s.binary).is_some(),
        })
        .collect()
}

#[tauri::command]
pub(crate) fn open_in_editor(
    path: String,
    editor: Option<String>,
    line: Option<u32>,
    col: Option<u32>,
) -> Result<String, String> {
    let trimmed = path.trim();
    if trimmed.is_empty() {
        return Err("Target path must not be empty".to_string());
    }
    let canon = std::fs::canonicalize(trimmed)
        .map_err(|e| format!("Failed to resolve target path: {e}"))?;

    let chosen_id = match editor.as_deref().map(str::trim).filter(|s| !s.is_empty()) {
        Some(id) => {
            if find_spec(id).is_none() {
                return Err(format!("Unsupported editor '{id}'"));
            }
            id.to_string()
        }
        None => EDITOR_ALLOWLIST
            .iter()
            .find(|s| resolve_in_path(s.binary).is_some())
            .map(|s| s.id.to_string())
            .ok_or_else(|| "No supported editor found in PATH".to_string())?,
    };

    let (bin, args) = build_editor_args(&chosen_id, &canon, line, col)?;
    let bin_path = resolve_in_path(&bin)
        .ok_or_else(|| format!("Editor binary '{bin}' is not available in PATH"))?;

    Command::new(bin_path)
        .args(&args)
        .stdin(Stdio::null())
        .stdout(Stdio::null())
        .stderr(Stdio::null())
        .spawn()
        .map_err(|e| format!("Failed to launch {chosen_id}: {e}"))?;

    Ok(chosen_id)
}

#[cfg(test)]
mod tests {
    use super::{build_editor_args, open_in_editor};
    use std::path::Path;

    #[test]
    fn rejects_unknown_editor_id() {
        let p = Path::new("/tmp");
        assert!(build_editor_args("rm -rf /", p, None, None).is_err());
        assert!(open_in_editor(".".to_string(), Some("sh".to_string()), None, None).is_err());
    }

    #[test]
    fn rejects_nonexistent_path() {
        assert!(open_in_editor("/nonexistent-pico-editor-target-xyz".to_string(), None, None, None).is_err());
    }

    #[test]
    fn formats_editor_args_for_files_and_dirs() {
        let f = Path::new("Cargo.toml");
        let (bin, args) = build_editor_args("code", f, Some(12), Some(4)).unwrap();
        assert_eq!(bin, "code");
        assert_eq!(args, vec!["--goto", "Cargo.toml:12:4"]);

        let (bin2, args2) = build_editor_args("zed", f, Some(8), None).unwrap();
        assert_eq!(bin2, "zed");
        assert_eq!(args2, vec!["Cargo.toml:8"]);

        let (bin3, args3) = build_editor_args("idea", f, Some(5), None).unwrap();
        assert_eq!(bin3, "idea");
        assert_eq!(args3, vec!["--line", "5", "Cargo.toml"]);

        let (bin4, args4) = build_editor_args("file-manager", Path::new("src/lib.rs"), None, None).unwrap();
        assert_eq!(bin4, "xdg-open");
        assert_eq!(args4, vec!["src"]);
    }
}
