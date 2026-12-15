//! Fuzzy ranking for the command palette (no GTK).
//!
//! The GTK3 palette matched substrings anywhere, so "split" ranked
//! `workspace.list` (s-p-l-i-t scattered through it) above "Split below".
//! Here a match is scored by where the query's characters land: a prefix
//! beats a word start, which beats a run of consecutive characters, which
//! beats scattered ones; shorter labels win ties.

/// Score `label` against `query` (case-insensitive), or None if the query's
/// characters do not all appear in order. Higher is better.
pub fn score(query: &str, label: &str) -> Option<i32> {
    let q: Vec<char> = query.trim().to_lowercase().chars().filter(|c| !c.is_whitespace()).collect();
    if q.is_empty() {
        return Some(0);
    }
    let l: Vec<char> = label.to_lowercase().chars().collect();
    let word_start = |i: usize| i == 0 || !l[i - 1].is_alphanumeric();
    let mut total = 0;
    let mut qi = 0;
    let mut prev: Option<usize> = None;
    for (i, &c) in l.iter().enumerate() {
        if qi == q.len() {
            break;
        }
        if c != q[qi] {
            continue;
        }
        let mut s = 1;
        if i == 0 {
            s += 12; // label prefix
        } else if word_start(i) {
            s += 8;
        }
        if prev == Some(i.wrapping_sub(1)) {
            s += 5; // consecutive
        } else if let Some(p) = prev {
            s -= ((i - p - 1) as i32).min(4); // gap
        }
        total += s;
        prev = Some(i);
        qi += 1;
    }
    if qi < q.len() {
        return None;
    }
    // Whole-word and whole-label matches, then shorter labels.
    let lower = label.to_lowercase();
    let qs: String = q.iter().collect();
    if lower.split(|c: char| !c.is_alphanumeric()).any(|w| w == qs) {
        total += 10;
    }
    Some(total * 4 - l.len() as i32 / 4)
}

/// Indices of `labels` that match `query`, best first (stable for ties).
pub fn rank<S: AsRef<str>>(query: &str, labels: &[S]) -> Vec<usize> {
    let mut scored: Vec<(usize, i32)> = labels
        .iter()
        .enumerate()
        .filter_map(|(i, l)| score(query, l.as_ref()).map(|s| (i, s)))
        .collect();
    scored.sort_by(|a, b| b.1.cmp(&a.1).then(a.0.cmp(&b.0)));
    scored.into_iter().map(|(i, _)| i).collect()
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn split_ranks_the_split_commands_first() {
        let labels =
            ["List workspaces (workspace.list)", "Split below", "Split beside", "Close pane"];
        let r = rank("split", &labels);
        assert_eq!(&r[..2], &[1, 2], "{:?}", r.iter().map(|i| labels[*i]).collect::<Vec<_>>());
    }

    #[test]
    fn word_starts_beat_scattered_letters() {
        assert!(score("nt", "New tab").unwrap() > score("nt", "Agent").unwrap());
        assert!(score("cp", "Close pane").unwrap() > score("cp", "Escape").unwrap_or(i32::MIN));
    }

    #[test]
    fn order_matters_and_case_does_not() {
        assert!(score("tsil", "list").is_none());
        assert!(score("SPLIT", "split below").is_some());
        assert_eq!(score("", "anything"), Some(0));
    }

    #[test]
    fn exact_word_wins_over_longer_word() {
        assert!(score("api", "Go to api").unwrap() > score("api", "Go to rapid-tests").unwrap());
    }

    #[test]
    fn a_workspace_name_with_a_space_finds_it() {
        let labels =
            ["New workspace", "Next agent waiting on you", "Go to default", "Go to Demo task"];
        let r = rank("demo task", &labels);
        assert_eq!(
            labels[r[0]],
            "Go to Demo task",
            "{:?}",
            r.iter().map(|i| labels[*i]).collect::<Vec<_>>()
        );
    }
}
