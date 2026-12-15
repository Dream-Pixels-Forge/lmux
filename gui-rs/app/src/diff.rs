//! What a task changed (no GTK): git runs here, the diff dialog and the
//! sidebar draw the result. A task is diffed against the merge base of its
//! recorded base branch, working tree included (what `lmux task diff`
//! shows); a workspace that is not a task, against HEAD.
//!
//! Inside a Flatpak the repository is on the host, so git runs through
//! `flatpak-spawn --host`.

use std::path::Path;
use std::process::Command;

/// One changed file. `added`/`removed` are None for binary files.
#[derive(Clone, Debug, PartialEq)]
pub struct FileStat {
    pub path: String,
    pub added: Option<u32>,
    pub removed: Option<u32>,
    pub untracked: bool,
}

/// Totals for a sidebar card.
#[derive(Clone, Copy, Debug, Default, PartialEq)]
pub struct Totals {
    pub files: u32,
    pub added: u32,
    pub removed: u32,
}

/// The kind of a line in a unified diff, for colouring.
#[derive(Clone, Copy, Debug, PartialEq)]
pub enum Line {
    Header,
    Hunk,
    Added,
    Removed,
    Context,
}

pub fn git(root: &Path, args: &[&str]) -> Result<String, String> {
    let sandboxed = Path::new("/.flatpak-info").exists();
    let mut cmd = if sandboxed {
        let mut c = Command::new("flatpak-spawn");
        c.arg("--host").arg(format!("--directory={}", root.display())).arg("git");
        c
    } else {
        let mut c = Command::new("git");
        c.current_dir(root);
        c
    };
    let out = cmd
        .args(["-c", "core.quotepath=off"])
        .args(args)
        .output()
        .map_err(|e| format!("git: {e}"))?;
    // `diff --no-index` exits 1 when the files differ: that is its answer.
    let differ = args.contains(&"--no-index") && out.status.code() == Some(1);
    if out.status.success() || differ {
        Ok(String::from_utf8_lossy(&out.stdout).into_owned())
    } else {
        Err(String::from_utf8_lossy(&out.stderr).trim().to_string())
    }
}

/// What to diff against: the merge base with `base` (a task), else HEAD.
pub fn base_commit(root: &Path, base: &str) -> Result<String, String> {
    if !base.is_empty() {
        if let Ok(mb) = git(root, &["merge-base", base, "HEAD"]) {
            return Ok(mb.trim().to_string());
        }
    }
    git(root, &["rev-parse", "HEAD"]).map(|s| s.trim().to_string())
}

/// Changed files: tracked changes since `since`, then untracked files.
pub fn files(root: &Path, since: &str) -> Result<Vec<FileStat>, String> {
    let mut out = parse_numstat(&git(root, &["diff", "--numstat", "-z", since])?);
    let new = git(root, &["ls-files", "--others", "--exclude-standard", "-z"])?;
    for path in new.split('\0').filter(|p| !p.is_empty()) {
        let lines = std::fs::read(root.join(path))
            .ok()
            .and_then(|b| (!b.contains(&0)).then(|| bytecount_lines(&b)));
        out.push(FileStat {
            path: path.to_string(),
            added: lines,
            removed: Some(0),
            untracked: true,
        });
    }
    Ok(out)
}

/// One file's unified diff.
pub fn file_diff(root: &Path, since: &str, f: &FileStat) -> Result<String, String> {
    if f.untracked {
        git(root, &["diff", "--no-index", "--", "/dev/null", &f.path])
    } else {
        git(root, &["diff", since, "--", &f.path])
    }
}

pub fn totals(files: &[FileStat]) -> Totals {
    files.iter().fold(Totals::default(), |t, f| Totals {
        files: t.files + 1,
        added: t.added + f.added.unwrap_or(0),
        removed: t.removed + f.removed.unwrap_or(0),
    })
}

/// `git diff --numstat -z`: "A\tR\tpath\0", or for a rename
/// "A\tR\t\0old\0new\0". Binary files have "-" counts.
pub fn parse_numstat(s: &str) -> Vec<FileStat> {
    let mut out = Vec::new();
    let mut parts = s.split('\0');
    while let Some(rec) = parts.next() {
        let mut f = rec.splitn(3, '\t');
        let (Some(a), Some(r), Some(path)) = (f.next(), f.next(), f.next()) else { continue };
        let path = if path.is_empty() {
            let _old = parts.next();
            parts.next().unwrap_or_default().to_string()
        } else {
            path.to_string()
        };
        out.push(FileStat {
            path,
            added: a.parse().ok(),
            removed: r.parse().ok(),
            untracked: false,
        });
    }
    out
}

pub fn classify(line: &str) -> Line {
    if line.starts_with("@@") {
        Line::Hunk
    } else if line.starts_with("+++")
        || line.starts_with("---")
        || line.starts_with("diff ")
        || line.starts_with("index ")
        || line.starts_with("new file")
        || line.starts_with("deleted file")
        || line.starts_with("similarity")
        || line.starts_with("rename ")
        || line.starts_with("Binary files")
    {
        Line::Header
    } else if line.starts_with('+') {
        Line::Added
    } else if line.starts_with('-') {
        Line::Removed
    } else {
        Line::Context
    }
}

/// A task's totals for its sidebar card. Events arrive often and git is
/// not free, so each worktree is read at most every few seconds.
pub fn task_totals(root: &str, base: &str) -> Option<Totals> {
    use std::collections::HashMap;
    use std::sync::{Mutex, OnceLock};
    use std::time::{Duration, Instant};
    type Seen = HashMap<String, (Instant, Option<Totals>)>;
    static CACHE: OnceLock<Mutex<Seen>> = OnceLock::new();
    let cache = CACHE.get_or_init(Default::default);
    if let Some((at, t)) = cache.lock().ok()?.get(root) {
        if at.elapsed() < Duration::from_secs(5) {
            return *t;
        }
    }
    let path = Path::new(root);
    let t = path.is_dir().then(|| base_commit(path, base).and_then(|b| files(path, &b)).ok());
    let t = t.flatten().map(|f| totals(&f));
    cache.lock().ok()?.insert(root.to_string(), (Instant::now(), t));
    t
}

/// "+12 −3" for a sidebar card; empty when nothing changed.
pub fn summary(t: Totals) -> String {
    if t.files == 0 {
        return String::new();
    }
    format!("+{} \u{2212}{}", t.added, t.removed)
}

fn bytecount_lines(b: &[u8]) -> u32 {
    let n = b.iter().filter(|c| **c == b'\n').count();
    (n + usize::from(!b.is_empty() && !b.ends_with(b"\n"))) as u32
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn numstat_with_renames_and_binaries() {
        let s = "3\t1\tsrc/a.rs\0-\t-\tlogo.png\0\
                 2\t0\t\0old name.txt\0new name.txt\0";
        let f = parse_numstat(s);
        assert_eq!(f.len(), 3);
        assert_eq!((f[0].path.as_str(), f[0].added, f[0].removed), ("src/a.rs", Some(3), Some(1)));
        assert_eq!((f[1].added, f[1].removed), (None, None));
        assert_eq!(f[2].path, "new name.txt");
        assert_eq!(totals(&f), Totals { files: 3, added: 5, removed: 1 });
        assert_eq!(summary(totals(&f)), "+5 \u{2212}1");
        assert_eq!(summary(Totals::default()), "");
    }

    #[test]
    fn classifies_diff_lines() {
        let kinds: Vec<Line> = [
            "diff --git a/x b/x",
            "--- a/x",
            "+++ b/x",
            "@@ -1,2 +1,2 @@ fn main",
            " same",
            "-old",
            "+new",
        ]
        .iter()
        .map(|l| classify(l))
        .collect();
        use Line::*;
        assert_eq!(kinds, vec![Header, Header, Header, Hunk, Context, Removed, Added]);
    }

    #[test]
    fn diffs_a_real_repository() {
        let dir = std::env::temp_dir().join(format!("lmux-diff-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).unwrap();
        let run = |args: &[&str]| git(&dir, args).unwrap();
        if git(&dir, &["init", "-q", "-b", "main"]).is_err() {
            return; // no git here
        }
        run(&[
            "-c",
            "user.email=t@t",
            "-c",
            "user.name=t",
            "commit",
            "-q",
            "--allow-empty",
            "-m",
            "0",
        ]);
        std::fs::write(dir.join("kept.txt"), "one\ntwo\n").unwrap();
        run(&["add", "kept.txt"]);
        run(&["-c", "user.email=t@t", "-c", "user.name=t", "commit", "-q", "-m", "1"]);
        run(&["switch", "-q", "-c", "task"]);
        std::fs::write(dir.join("kept.txt"), "one\nTWO\nthree\n").unwrap();
        std::fs::write(dir.join("fresh.txt"), "a\nb").unwrap();

        let since = base_commit(&dir, "main").unwrap();
        let f = files(&dir, &since).unwrap();
        let kept = f.iter().find(|f| f.path == "kept.txt").unwrap();
        assert_eq!((kept.added, kept.removed, kept.untracked), (Some(2), Some(1), false));
        let fresh = f.iter().find(|f| f.path == "fresh.txt").unwrap();
        assert_eq!((fresh.added, fresh.untracked), (Some(2), true));
        let d = file_diff(&dir, &since, kept).unwrap();
        assert!(d.contains("+TWO") && d.contains("-two"), "{d}");
        assert!(file_diff(&dir, &since, fresh).unwrap().contains("+b"));
        let _ = std::fs::remove_dir_all(&dir);
    }
}
