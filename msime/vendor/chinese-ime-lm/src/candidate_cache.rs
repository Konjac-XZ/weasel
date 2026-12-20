//! Per-reranker trie for candidate *positions*, scoped to one committed
//! prefix. The previous decision's score accounting lives elsewhere: matching
//! a path from an older decision must never change the f32 addition order.
use super::*;
use std::mem::size_of;

pub(super) const ROOT: usize = usize::MAX;
const MIB: usize = 1024 * 1024;

/// One immutable position. Keep all layers in one allocation per position.
/// Children are indices into the bounded slot array, never owning pointers.
pub(super) struct Position {
    pub hidden: Arc<HiddenState>,
    kv: Box<[f32]>,
}

impl Position {
    pub fn from_batch(
        keys: &[Vec<f32>],
        values: &[Vec<f32>],
        row: usize,
        hidden: Arc<HiddenState>,
    ) -> Self {
        let width = hidden.values.len();
        let range = row * width..(row + 1) * width;
        let mut kv = Vec::with_capacity(2 * width * keys.len());
        for (k, v) in keys.iter().zip(values) {
            kv.extend_from_slice(&k[range.clone()]);
            kv.extend_from_slice(&v[range.clone()]);
        }
        Self {
            hidden,
            kv: kv.into_boxed_slice(),
        }
    }

    #[inline]
    pub fn layer(&self, layer: usize) -> (&[f32], &[f32]) {
        let width = self.hidden.values.len();
        let start = layer * width * 2;
        self.kv[start..start + 2 * width].split_at(width)
    }
}

struct Slot {
    parent: usize,
    child: usize,
    sibling: usize,
    token: u32,
    touched: u64,
    position: Position,
}

pub(super) struct CandidateCache {
    slots: Vec<Slot>,
    root: usize,
    round: u64,
    pub limit: usize,
}

impl CandidateCache {
    pub fn new(model: &SentenceModel) -> Self {
        // Bound persistent KV + hidden vectors per worker. Reserve room for
        // the longest possible committed prefix, even if it is currently
        // empty. No previous score or cache key owns a position.
        let width = model.config.n_embd;
        let layers = model.config.n_layer;
        let budget: usize = if width <= 256 { 4 * MIB } else { 8 * MIB };
        let hidden = size_of::<HiddenState>() + 2 * size_of::<usize>() + width * size_of::<f32>();
        let kv = 2 * layers * width * size_of::<f32>();
        let prefix = (model.context_chars() + 1) * kv + 2 * layers * size_of::<Vec<f32>>() + hidden;
        // Allow additional space for allocation headers and alignment.
        let slot = size_of::<Slot>() + kv + hidden + 128;
        let limit = (budget.saturating_sub(prefix + 4096) / slot).min(384);
        Self::with_limit(limit)
    }

    pub(super) fn with_limit(limit: usize) -> Self {
        Self {
            slots: Vec::with_capacity(limit),
            root: ROOT,
            round: 0,
            limit,
        }
    }

    pub fn clear(&mut self) {
        self.slots.clear();
        self.root = ROOT;
        self.round = 0;
    }

    #[inline]
    pub fn node(&self, index: usize) -> &Position {
        &self.slots[index].position
    }

    pub fn is_older(&self, index: usize) -> bool {
        self.slots[index].touched != self.round
    }

    /// Return the longest already-computed prefix of this path.
    pub fn path(&self, tokens: &[u32]) -> Vec<usize> {
        let mut path = Vec::new();
        let mut child = self.root;
        for &token in tokens {
            while child != ROOT && self.slots[child].token != token {
                child = self.slots[child].sibling;
            }
            if child == ROOT {
                break;
            }
            path.push(child);
            child = self.slots[child].child;
        }
        path
    }

    fn first(&mut self, parent: usize) -> &mut usize {
        if parent == ROOT {
            &mut self.root
        } else {
            &mut self.slots[parent].child
        }
    }

    pub fn begin_round(&mut self) {
        self.round = self.round.wrapping_add(1);
        if self.round == 0 {
            for slot in &mut self.slots {
                slot.touched = 0;
            }
            self.round = 1;
        }
    }

    /// Mark all reused paths before choosing victims. No current parent may
    /// be evicted while there are still rows referring to its slot.
    pub fn touch(&mut self, path: &[usize]) {
        for &index in path {
            self.slots[index].touched = self.round;
        }
    }

    fn evict(&mut self) -> Option<usize> {
        let victim = self
            .slots
            .iter()
            .enumerate()
            .filter(|(_, slot)| slot.child == ROOT && slot.touched != self.round)
            .min_by_key(|(_, slot)| slot.touched)
            .map(|(index, _)| index)?;
        let parent = self.slots[victim].parent;
        let next = self.slots[victim].sibling;
        let mut cursor = *self.first(parent);
        if cursor == victim {
            *self.first(parent) = next;
        } else {
            while self.slots[cursor].sibling != victim {
                cursor = self.slots[cursor].sibling;
            }
            self.slots[cursor].sibling = next;
        }
        Some(victim)
    }

    /// Called once per unique new row, in topological order. Once all
    /// slots refer to current paths, leave excess rows uncached.
    pub fn insert(&mut self, parent: usize, token: u32, position: Position) -> Option<usize> {
        let id = if self.slots.len() < self.limit {
            self.slots.len()
        } else {
            self.evict()?
        };
        let sibling = std::mem::replace(self.first(parent), id);
        let slot = Slot {
            parent,
            child: ROOT,
            sibling,
            token,
            touched: self.round,
            position,
        };
        if id == self.slots.len() {
            self.slots.push(slot);
        } else {
            self.slots[id] = slot;
        }
        Some(id)
    }

    pub fn len(&self) -> usize {
        self.slots.len()
    }
}

/// The previous decision retains just scores and segment boundaries. A
/// prefix found in older decisions supplies KV, never a cumulative score.
pub(super) struct CandidateRun {
    pub cumulative: Vec<f32>,
    pub starts: Vec<usize>,
    pub skip: usize,
}
pub(super) type ScoredTail = (Vec<u32>, Arc<CandidateRun>);
