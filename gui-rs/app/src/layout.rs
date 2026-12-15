//! A tab's split tree, rebuilt from the daemon's panes (no GTK).
//!
//! The daemon records, for each pane, the pane it was split from and the
//! direction (`v`: stacked below, `h`: beside). Replaying the splits in
//! creation order (pane ids grow) gives the tree the GTK3 GUI drew.

use lmux_client::Pane;

#[derive(Clone, Debug, PartialEq, Eq)]
pub enum Node {
    Leaf(u32),
    /// `vertical`: `first` above `second`; otherwise side by side.
    Split {
        vertical: bool,
        first: Box<Node>,
        second: Box<Node>,
    },
}

impl Node {
    #[cfg(test)]
    pub fn leaves(&self) -> Vec<u32> {
        match self {
            Node::Leaf(id) => vec![*id],
            Node::Split { first, second, .. } => {
                let mut v = first.leaves();
                v.extend(second.leaves());
                v
            }
        }
    }

    /// Replace the leaf `target` with a split of it and `new`. False if
    /// `target` is not in the tree.
    fn split(&mut self, target: u32, new: u32, vertical: bool) -> bool {
        match self {
            Node::Leaf(id) if *id == target => {
                *self = Node::Split {
                    vertical,
                    first: Box::new(Node::Leaf(target)),
                    second: Box::new(Node::Leaf(new)),
                };
                true
            }
            Node::Leaf(_) => false,
            Node::Split { first, second, .. } => {
                first.split(target, new, vertical) || second.split(target, new, vertical)
            }
        }
    }
}

/// The tree of one tab's panes, or None when it has none. A pane split
/// from a pane that has since closed is split off the whole tab instead.
pub fn build(panes: &[&Pane]) -> Option<Node> {
    let mut sorted: Vec<&&Pane> = panes.iter().collect();
    sorted.sort_by_key(|p| p.id);
    let mut it = sorted.into_iter();
    let mut root = Node::Leaf(it.next()?.id);
    for p in it {
        let vertical = p.split_dir != "h";
        if p.split_from == 0 || !root.split(p.split_from, p.id, vertical) {
            root =
                Node::Split { vertical, first: Box::new(root), second: Box::new(Node::Leaf(p.id)) };
        }
    }
    Some(root)
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Dir {
    Up,
    Down,
    Left,
    Right,
}

/// A pane's on-screen box: x, y, width, height.
pub type Rect = (f64, f64, f64, f64);

/// The pane to move focus to from `from` in direction `dir`: among panes
/// entirely on that side, the one overlapping most along the other axis,
/// then the nearest.
pub fn neighbor(rects: &[(u32, Rect)], from: u32, dir: Dir) -> Option<u32> {
    let &(_, (fx, fy, fw, fh)) = rects.iter().find(|(id, _)| *id == from)?;
    let eps = 1.0;
    rects
        .iter()
        .filter(|(id, _)| *id != from)
        .filter_map(|&(id, (x, y, w, h))| {
            let (gap, overlap) = match dir {
                Dir::Left if x + w <= fx + eps => (fx - (x + w), span(fy, fh, y, h)),
                Dir::Right if x >= fx + fw - eps => (x - (fx + fw), span(fy, fh, y, h)),
                Dir::Up if y + h <= fy + eps => (fy - (y + h), span(fx, fw, x, w)),
                Dir::Down if y >= fy + fh - eps => (y - (fy + fh), span(fx, fw, x, w)),
                _ => return None,
            };
            (overlap > 0.0).then_some((id, gap, overlap))
        })
        .min_by(|a, b| a.1.total_cmp(&b.1).then(b.2.total_cmp(&a.2)))
        .map(|(id, ..)| id)
}

fn span(a: f64, al: f64, b: f64, bl: f64) -> f64 {
    ((a + al).min(b + bl) - a.max(b)).max(0.0)
}

#[cfg(test)]
mod tests {
    use super::*;

    fn pane(id: u32, from: u32, dir: &str) -> Pane {
        Pane { id, split_from: from, split_dir: dir.into(), ..Default::default() }
    }

    fn leaf(id: u32) -> Box<Node> {
        Box::new(Node::Leaf(id))
    }

    #[test]
    fn single_pane_is_a_leaf() {
        let p = [pane(4, 0, "")];
        assert_eq!(build(&p.iter().collect::<Vec<_>>()), Some(Node::Leaf(4)));
        assert_eq!(build(&[]), None);
    }

    #[test]
    fn splits_replay_in_creation_order() {
        // 1 | (2 over 3): split 1 beside, then 2 below.
        let p = [pane(3, 2, "v"), pane(1, 0, ""), pane(2, 1, "h")];
        let t = build(&p.iter().collect::<Vec<_>>()).unwrap();
        assert_eq!(
            t,
            Node::Split {
                vertical: false,
                first: leaf(1),
                second: Box::new(Node::Split { vertical: true, first: leaf(2), second: leaf(3) }),
            }
        );
        assert_eq!(t.leaves(), vec![1, 2, 3]);
    }

    #[test]
    fn a_split_off_a_closed_pane_goes_on_the_whole_tab() {
        // Pane 2 was closed; 3 was split from it.
        let p = [pane(1, 0, ""), pane(3, 2, "v")];
        let t = build(&p.iter().collect::<Vec<_>>()).unwrap();
        assert_eq!(t, Node::Split { vertical: true, first: leaf(1), second: leaf(3) });
    }

    #[test]
    fn neighbors_by_geometry() {
        //  1 | 2
        //  --+--
        //  3 | 2
        let r = [
            (1, (0.0, 0.0, 100.0, 50.0)),
            (3, (0.0, 50.0, 100.0, 50.0)),
            (2, (100.0, 0.0, 100.0, 100.0)),
        ];
        assert_eq!(neighbor(&r, 1, Dir::Right), Some(2));
        assert_eq!(neighbor(&r, 1, Dir::Down), Some(3));
        assert_eq!(neighbor(&r, 3, Dir::Up), Some(1));
        assert_eq!(neighbor(&r, 2, Dir::Left), Some(1)); // first by overlap, then order
        assert_eq!(neighbor(&r, 1, Dir::Left), None);
        assert_eq!(neighbor(&r, 9, Dir::Left), None);
    }
}
