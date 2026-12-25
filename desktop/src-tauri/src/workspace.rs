use std::path::PathBuf;
use std::process::Command;

pub(crate) fn validate_workspace_dir_inner(path: &str) -> Result<String, String> {
    let trimmed = path.trim();
    if trimmed.is_empty() {
        return Err("Workspace path must not be empty".to_string());
    }
    let pb = PathBuf::from(trimmed);
    let canon = std::fs::canonicalize(&pb)
        .map_err(|e| format!("Failed to resolve workspace path: {e}"))?;
    if !canon.is_dir() {
        return Err("The specified path is not a directory".to_string());
    }
    Ok(canon.to_string_lossy().into_owned())
}

#[tauri::command]
pub(crate) fn validate_workspace_dir(path: String) -> Result<String, String> {
    validate_workspace_dir_inner(&path)
}

#[tauri::command]
pub(crate) async fn pick_workspace_dir() -> Result<Option<String>, String> {
    tauri::async_runtime::spawn_blocking(pick_workspace_dir_sync)
        .await
        .map_err(|e| format!("Failed to join directory picker task: {e}"))?
}

fn pick_workspace_dir_sync() -> Result<Option<String>, String> {
    #[cfg(target_os = "linux")]
    {
        if let Ok(out) = Command::new("zenity")
            .args(["--file-selection", "--directory", "--title=Select workspace directory"])
            .output()
        {
            if out.status.success() {
                let s = String::from_utf8_lossy(&out.stdout).trim().to_string();
                if !s.is_empty() {
                    return Ok(Some(s));
                }
            }
            return Ok(None);
        }
        if let Ok(out) = Command::new("kdialog")
            .args(["--getexistingdirectory", "."])
            .output()
        {
            if out.status.success() {
                let s = String::from_utf8_lossy(&out.stdout).trim().to_string();
                if !s.is_empty() {
                    return Ok(Some(s));
                }
            }
            return Ok(None);
        }
        Ok(None)
    }
    #[cfg(target_os = "macos")]
    {
        let out = Command::new("osascript")
            .args(["-e", "POSIX path of (choose folder with prompt \"Select workspace directory\")"])
            .output()
            .map_err(|e| e.to_string())?;
        if out.status.success() {
            let s = String::from_utf8_lossy(&out.stdout).trim().to_string();
            if !s.is_empty() {
                return Ok(Some(s));
            }
        }
        Ok(None)
    }
    #[cfg(not(any(target_os = "linux", target_os = "macos")))]
    {
        Ok(None)
    }
}

#[cfg(test)]
mod tests {
    use super::validate_workspace_dir_inner;

    #[test]
    fn validates_workspace_directory() {
        assert!(validate_workspace_dir_inner(".").is_ok());
        assert!(validate_workspace_dir_inner("").is_err());
        assert!(validate_workspace_dir_inner("/nonexistent-pico-dir-xyz").is_err());
    }
}
