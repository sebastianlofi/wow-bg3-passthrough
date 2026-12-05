//! A folder and a file that only this user reaches, by the system's own means.
//!
//! Unix: mode 0700 on the folder, 0600 on a file, and a folder is private when no group or other bit is set.
//! Windows has no mode bits: the link folder lies in the user's own profile (the mod's data folder under BG3's
//! profile), which Windows keeps from other users by its access lists, so nothing is set and such a folder counts
//! as private.
use std::{fs, io, path::Path};

/// Makes `dir` this user's alone.
pub fn make_private(dir: &Path) -> io::Result<()> {
    #[cfg(unix)]
    {
        use std::os::unix::fs::PermissionsExt;
        fs::set_permissions(dir, fs::Permissions::from_mode(0o700))
    }
    #[cfg(not(unix))]
    {
        fs::metadata(dir).map(|_| ())
    }
}

/// Whether nobody but its owner reaches what `meta` describes.
pub fn is_private(meta: &fs::Metadata) -> bool {
    #[cfg(unix)]
    {
        use std::os::unix::fs::PermissionsExt;
        meta.permissions().mode() & 0o077 == 0
    }
    #[cfg(not(unix))]
    {
        let _ = meta;
        true
    }
}

/// `options` for a file only this user may read or write.
pub fn private_file(options: &mut fs::OpenOptions) -> &mut fs::OpenOptions {
    #[cfg(unix)]
    {
        use std::os::unix::fs::OpenOptionsExt;
        options.mode(0o600);
    }
    options
}
