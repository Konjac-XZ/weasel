//! Bounded personal word-sequence counts. Only the worker owns SQLite.
use rusqlite::{params, Connection};
use std::{
    borrow::Cow,
    collections::HashMap,
    path::PathBuf,
    sync::{
        atomic::{AtomicU64, AtomicU8, Ordering},
        mpsc::{self, SyncSender},
        Arc, Mutex, OnceLock, RwLock, Weak,
    },
    thread::JoinHandle,
    time::{Duration, Instant},
};
use unicode_bidi::{BidiInfo, Level};

const LIMIT: usize = 200_000;
const BATCH: usize = 64;
const DELAY: Duration = Duration::from_secs(2);

// Keep these Default_Ignorable_Code_Point ranges in sync with the Lua filter.
fn is_ignorable(character: char) -> bool {
    matches!(character as u32,
        0x00AD | 0x034F | 0x061C | 0x115F..=0x1160 | 0x17B4..=0x17B5 |
        0x180B..=0x180F | 0x200B..=0x200F | 0x202A..=0x202E | 0x2060..=0x206F |
        0x3164 | 0xFE00..=0xFE0F | 0xFEFF | 0xFFA0 | 0xFFF0..=0xFFF8 |
        0x1BCA0..=0x1BCA3 | 0x1D173..=0x1D17A | 0xE0000..=0xE0FFF
    )
}

fn visible_text(text: &str) -> Cow<'_, str> {
    if text.contains(is_ignorable) {
        return Cow::Owned(
            text.chars()
                .filter(|&character| !is_ignorable(character))
                .collect(),
        );
    }
    Cow::Borrowed(text)
}

fn is_bidi_control(character: char) -> bool {
    matches!(character as u32, 0x061C | 0x200E..=0x200F | 0x202A..=0x202E | 0x2066..=0x2069)
}

pub(crate) fn blacklist_visual_text(text: &str) -> String {
    let bidi = BidiInfo::new(text, Some(Level::ltr()));
    let mut visible = String::with_capacity(text.len());
    for paragraph in &bidi.paragraphs {
        let reordered = bidi.reorder_line(paragraph, paragraph.range.clone());
        visible.push_str(&visible_text(&reordered));
    }
    visible
}

fn matches_blocked(text: &str, blocked: &[String]) -> bool {
    let visible = visible_text(text);
    if blocked.iter().any(|fragment| visible.contains(fragment)) {
        return true;
    }
    if !text.contains(is_bidi_control) {
        return false;
    }
    let visual = blacklist_visual_text(text);
    blocked.iter().any(|fragment| visual.contains(fragment))
}

#[derive(Clone, Debug)]
pub(crate) struct Transition {
    pub earlier: String,
    pub previous: String,
    pub word: String,
    pub times: u32,
}
#[derive(Default)]
struct Counts {
    next: HashMap<String, u32>,
    total: u64,
}
impl Counts {
    fn add(&mut self, word: &str, times: u32) {
        let n = self.next.entry(word.into()).or_default();
        let old = *n;
        *n = n.saturating_add(times);
        self.total += u64::from(*n - old);
    }
}
#[derive(Default)]
pub(crate) struct Model {
    pairs: HashMap<String, Counts>,
    triples: HashMap<String, HashMap<String, Counts>>,
    words: Counts,
}
impl Model {
    pub(crate) fn add(&mut self, t: &Transition) {
        self.pairs
            .entry(t.previous.clone())
            .or_default()
            .add(&t.word, t.times);
        self.words.add(&t.word, t.times);
        if !t.previous.is_empty() {
            self.triples
                .entry(t.earlier.clone())
                .or_default()
                .entry(t.previous.clone())
                .or_default()
                .add(&t.word, t.times);
        }
    }
    pub(crate) fn confidence(&self, previous: &str) -> f64 {
        let n = self.pairs.get(previous).map_or(0., |c| c.total as f64);
        (n / (n + 8.)).min(0.5)
    }
    pub(crate) fn probability(&self, earlier: &str, previous: &str, word: &str) -> f64 {
        let Some(pair) = self.pairs.get(previous) else {
            return 0.;
        };
        let count = |c: &Counts| f64::from(*c.next.get(word).unwrap_or(&0));
        let bigram = 0.8 * count(pair) / pair.total as f64
            + 0.2 * count(&self.words) / self.words.total.max(1) as f64;
        match self.triples.get(earlier).and_then(|c| c.get(previous)) {
            Some(c) => {
                (count(c) - 0.75).max(0.) / c.total as f64
                    + 0.75 * c.next.len() as f64 / c.total as f64 * bigram
            }
            None => bigram,
        }
    }
}

#[derive(Clone, Debug)]
pub(crate) struct Row {
    pub text: String,
    pub base: f64,
    pub dictionary: bool,
    pub words: Vec<String>,
    pub weights: Vec<f64>,
    pub eligible: bool,
}
pub(crate) fn adjust(model: &Model, earlier: &str, previous: &str, rows: &[Row]) -> Vec<f64> {
    let mut result: Vec<f64> = rows.iter().map(|r| r.base).collect();
    if rows.is_empty() {
        return result;
    }
    // Ordinary homophones: blend normalized prior probability and personal probability.
    if rows[0].dictionary && !previous.is_empty() {
        let width = rows[0].text.chars().count();
        let group: Vec<usize> = rows
            .iter()
            .take(16)
            .enumerate()
            .take_while(|(_, r)| {
                r.dictionary && r.eligible && r.base.is_finite() && r.text.chars().count() == width
            })
            .map(|(i, _)| i)
            .collect();
        let mu = model.confidence(previous);
        let personal: Vec<f64> = group
            .iter()
            .map(|&i| model.probability(earlier, previous, &rows[i].text))
            .collect();
        let total: f64 = personal.iter().sum();
        if group.len() >= 2 && mu > 0. && total > 0. {
            let max = group
                .iter()
                .map(|&i| rows[i].base)
                .fold(f64::NEG_INFINITY, f64::max);
            let prior_total: f64 = group.iter().map(|&i| (rows[i].base - max).exp()).sum();
            for (&i, p) in group.iter().zip(personal) {
                let prior = (rows[i].base - max).exp() / prior_total;
                // Keep the same additive normalization as the original log score.
                let mixed = ((1. - mu) * prior + mu * p / total).ln() + max + prior_total.ln();
                result[i] = mixed.min(rows[i].base + 2.5);
            }
        }
    }
    for (i, row) in rows
        .iter()
        .enumerate()
        .filter(|(_, r)| !r.dictionary && r.eligible && r.base.is_finite())
    {
        if row.words.len() != row.weights.len() || row.words.is_empty() {
            continue;
        }
        let mut a = earlier;
        let mut b = previous;
        let mut delta = 0.;
        for (word, &weight) in row.words.iter().zip(&row.weights) {
            if !weight.is_finite() {
                delta = 0.;
                break;
            }
            let mu = model.confidence(b);
            let reference = weight.clamp(-30., 0.).exp();
            delta += ((1. - mu) + mu * model.probability(a, b, word) / reference)
                .ln()
                .min(2.5);
            a = b;
            b = word;
        }
        result[i] += delta / row.text.chars().count().max(1) as f64;
    }
    result
}

struct Core {
    model: RwLock<Model>,
    version: AtomicU64,
    backlog: AtomicU64,
    state: AtomicU8, // 0 loading, 1 ready, 2 write failure, 3 load failure
}
enum Message {
    Record(Vec<Transition>),
    Stop,
}
pub(crate) struct Store {
    core: Arc<Core>,
    blocked: Arc<[String]>,
    sender: SyncSender<Message>,
    worker: Mutex<Option<JoinHandle<()>>>,
}
struct RegistryEntry {
    store: Weak<Store>,
    core: Weak<Core>,
}
type Registry = Mutex<HashMap<PathBuf, RegistryEntry>>;
static STORES: OnceLock<Registry> = OnceLock::new();
impl Store {
    pub(crate) fn open_shared(
        path: PathBuf,
        mut blocked: Vec<String>,
    ) -> Result<Arc<Self>, String> {
        if !path.is_absolute() {
            return Err("absolute personal database path required".into());
        }
        blocked.retain_mut(|fragment| {
            if let Cow::Owned(visible) = visible_text(fragment) {
                *fragment = visible;
            }
            !fragment.is_empty()
        });
        blocked.sort_unstable();
        blocked.dedup();
        let blocked: Arc<[String]> = blocked.into();
        let filename = path
            .file_name()
            .ok_or("personal database filename required")?;
        let parent = path.parent().ok_or("personal database parent required")?;
        std::fs::create_dir_all(parent).map_err(|e| e.to_string())?;
        let key = match path.canonicalize() {
            Ok(key) => key,
            Err(e) if e.kind() == std::io::ErrorKind::NotFound => parent
                .canonicalize()
                .map_err(|e| e.to_string())?
                .join(filename),
            Err(e) => return Err(e.to_string()),
        };
        let mut registry = STORES
            .get_or_init(Default::default)
            .lock()
            .map_err(|_| "personal registry poisoned")?;
        if let Some(entry) = registry.get(&key) {
            if let Some(store) = entry.store.upgrade() {
                return if store.blocked == blocked {
                    Ok(store)
                } else {
                    Err("personal database already open with a different blacklist".into())
                };
            }
            // The last handle can already be dropping while the worker still flushes.
            if entry.core.strong_count() > 0 {
                return Err("personal database is still closing".into());
            }
        }
        let core = Arc::new(Core {
            model: RwLock::new(Model::default()),
            version: AtomicU64::new(0),
            state: AtomicU8::new(0),
            backlog: AtomicU64::new(0),
        });
        let (sender, receiver) = mpsc::sync_channel(4096);
        let shared = core.clone();
        let worker_blocked = blocked.clone();
        let worker = std::thread::Builder::new()
            .name("msime-personal".into())
            .spawn(move || {
                if std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
                    run(&path, &worker_blocked, &shared, receiver)
                }))
                .is_err()
                {
                    shared.state.store(3, Ordering::Release);
                }
            })
            .map_err(|e| e.to_string())?;
        let store = Arc::new(Self {
            core,
            blocked,
            sender,
            worker: Mutex::new(Some(worker)),
        });
        registry.retain(|_, entry| entry.core.strong_count() > 0);
        registry.insert(
            key,
            RegistryEntry {
                store: Arc::downgrade(&store),
                core: Arc::downgrade(&store.core),
            },
        );
        Ok(store)
    }
    pub(crate) fn info(&self) -> (u64, &'static str) {
        (
            self.core.version.load(Ordering::Acquire),
            match self.core.state.load(Ordering::Acquire) {
                0 => "loading",
                1 => "ready",
                2 => "write-failed",
                _ => "load-failed",
            },
        )
    }
    pub(crate) fn record(&self, mut transitions: Vec<Transition>) -> Result<(), String> {
        if !matches!(self.core.state.load(Ordering::Acquire), 1 | 2) {
            return Err("personal store not loaded".into());
        }
        if !self.blocked.is_empty() {
            transitions.retain_mut(|transition| {
                let pair = [&transition.previous[..], &transition.word].concat();
                if matches_blocked(&pair, &self.blocked) {
                    return false;
                }
                if !transition.earlier.is_empty()
                    && matches_blocked(
                        &[transition.earlier.as_str(), pair.as_str()].concat(),
                        &self.blocked,
                    )
                {
                    transition.earlier.clear();
                }
                true
            });
        }
        if transitions.is_empty() {
            return Ok(());
        }
        let n = transitions.len() as u64;
        // Older stable compilers expose this operation only as fetch_update.
        #[allow(deprecated)]
        self.core
            .backlog
            .fetch_update(Ordering::AcqRel, Ordering::Acquire, |old| {
                (old + n <= 65536).then_some(old + n)
            })
            .map_err(|_| "personal pending limit reached")?;
        if self.sender.try_send(Message::Record(transitions)).is_err() {
            self.core.backlog.fetch_sub(n, Ordering::AcqRel);
            return Err("personal queue full or closed".into());
        }
        Ok(())
    }
    pub(crate) fn score(&self, a: &str, b: &str, rows: &[Row]) -> (Vec<f64>, u64, &'static str) {
        let (_, status) = self.info();
        if !matches!(status, "ready" | "write-failed") {
            return (rows.iter().map(|r| r.base).collect(), self.info().0, status);
        }
        match self.core.model.try_read() {
            Ok(model) => {
                let version = self.core.version.load(Ordering::Acquire);
                (adjust(&model, a, b, rows), version, status)
            }
            Err(_) => (rows.iter().map(|r| r.base).collect(), self.info().0, "busy"),
        }
    }
}
impl Drop for Store {
    fn drop(&mut self) {
        let _ = self.sender.send(Message::Stop);
        if let Ok(worker) = self.worker.get_mut() {
            if let Some(worker) = worker.take() {
                let _ = worker.join();
            }
        }
    }
}
fn open_database(path: &std::path::Path) -> rusqlite::Result<Connection> {
    if let Some(parent) = path.parent() {
        std::fs::create_dir_all(parent)
            .map_err(|e| rusqlite::Error::ToSqlConversionFailure(Box::new(e)))?;
    }
    let db = Connection::open(path)?;
    db.busy_timeout(Duration::from_millis(200))?;
    if db.query_row("PRAGMA user_version", [], |r| r.get::<_, i64>(0))? > 1 {
        return Err(rusqlite::Error::InvalidQuery);
    }
    db.execute_batch("PRAGMA journal_mode=WAL; CREATE TABLE IF NOT EXISTS pairs(previous TEXT NOT NULL,word TEXT NOT NULL,n INTEGER NOT NULL CHECK(n>0),PRIMARY KEY(previous,word)); CREATE TABLE IF NOT EXISTS triples(earlier TEXT NOT NULL,previous TEXT NOT NULL,word TEXT NOT NULL,n INTEGER NOT NULL CHECK(n>0),PRIMARY KEY(earlier,previous,word)); PRAGMA user_version=1;")?;
    Ok(db)
}
fn remove_blocked_history(db: &mut Connection, blocked: &[String]) -> rusqlite::Result<()> {
    if blocked.is_empty() {
        return Ok(());
    }
    let tx = db.transaction_with_behavior(rusqlite::TransactionBehavior::Immediate)?;
    {
        let mut read = tx.prepare("SELECT previous, word FROM pairs")?;
        let rows = read.query_map([], |row| {
            Ok((row.get::<_, String>(0)?, row.get::<_, String>(1)?))
        })?;
        let mut matches = Vec::new();
        for row in rows {
            let (previous, word) = row?;
            if matches_blocked(&[previous.as_str(), word.as_str()].concat(), blocked) {
                matches.push((previous, word));
            }
        }
        let mut delete = tx.prepare("DELETE FROM pairs WHERE previous = ?1 AND word = ?2")?;
        for (previous, word) in matches {
            delete.execute(params![previous, word])?;
        }
    }
    {
        let mut read = tx.prepare("SELECT earlier, previous, word FROM triples")?;
        let rows = read.query_map([], |row| {
            Ok((
                row.get::<_, String>(0)?,
                row.get::<_, String>(1)?,
                row.get::<_, String>(2)?,
            ))
        })?;
        let mut matches = Vec::new();
        for row in rows {
            let (earlier, previous, word) = row?;
            if matches_blocked(
                &[earlier.as_str(), previous.as_str(), word.as_str()].concat(),
                blocked,
            ) {
                matches.push((earlier, previous, word));
            }
        }
        let mut delete =
            tx.prepare("DELETE FROM triples WHERE earlier = ?1 AND previous = ?2 AND word = ?3")?;
        for (earlier, previous, word) in matches {
            delete.execute(params![earlier, previous, word])?;
        }
    }
    tx.commit()
}
fn load(db: &Connection) -> rusqlite::Result<Model> {
    let mut model = Model::default();
    let mut stmt = db.prepare("SELECT previous,word,n FROM pairs")?;
    let rows = stmt.query_map([], |r| {
        Ok((
            r.get::<_, String>(0)?,
            r.get::<_, String>(1)?,
            r.get::<_, u32>(2)?,
        ))
    })?;
    for row in rows {
        let (b, w, n) = row?;
        model.pairs.entry(b).or_default().add(&w, n);
        model.words.add(&w, n);
    }
    let mut stmt = db.prepare("SELECT earlier,previous,word,n FROM triples")?;
    let rows = stmt.query_map([], |r| {
        Ok((
            r.get::<_, String>(0)?,
            r.get::<_, String>(1)?,
            r.get::<_, String>(2)?,
            r.get::<_, u32>(3)?,
        ))
    })?;
    for row in rows {
        let (a, b, w, n) = row?;
        model
            .triples
            .entry(a)
            .or_default()
            .entry(b)
            .or_default()
            .add(&w, n);
    }
    Ok(model)
}
fn save(db: &mut Connection, pending: &[Transition]) -> rusqlite::Result<bool> {
    let tx = db.transaction()?;
    for t in pending {
        tx.execute("INSERT INTO pairs VALUES(?1,?2,?3) ON CONFLICT(previous,word) DO UPDATE SET n=min(4294967295,n+excluded.n)",params![t.previous,t.word,t.times])?;
        if !t.previous.is_empty() {
            tx.execute("INSERT INTO triples VALUES(?1,?2,?3,?4) ON CONFLICT(earlier,previous,word) DO UPDATE SET n=min(4294967295,n+excluded.n)",params![t.earlier,t.previous,t.word,t.times])?;
        }
    }
    let count = |c: &Connection| {
        c.query_row(
            "SELECT (SELECT count(*) FROM pairs)+(SELECT count(*) FROM triples)",
            [],
            |r| r.get::<_, i64>(0),
        )
    };
    let decay = count(&tx)? > LIMIT as i64;
    if decay {
        while count(&tx)? > (LIMIT * 3 / 4) as i64 {
            tx.execute_batch("DELETE FROM pairs WHERE n<2; UPDATE pairs SET n=n/2; DELETE FROM triples WHERE n<2; UPDATE triples SET n=n/2;")?;
        }
    }
    tx.commit()?;
    Ok(decay)
}
fn run(path: &std::path::Path, blocked: &[String], core: &Core, receiver: mpsc::Receiver<Message>) {
    let Ok(mut db) = open_database(path) else {
        core.state.store(3, Ordering::Release);
        return;
    };
    let Ok(model) = remove_blocked_history(&mut db, blocked).and_then(|()| load(&db)) else {
        core.state.store(3, Ordering::Release);
        return;
    };
    *core.model.write().unwrap() = model;
    core.version.fetch_add(1, Ordering::AcqRel);
    core.state.store(1, Ordering::Release);
    let mut pending = Vec::new();
    let mut due = Instant::now() + DELAY;
    let mut retry = Instant::now();
    loop {
        let message = receiver.recv_timeout(Duration::from_millis(100));
        let stop = matches!(
            message,
            Ok(Message::Stop) | Err(mpsc::RecvTimeoutError::Disconnected)
        );
        if let Ok(Message::Record(transitions)) = message {
            if pending.is_empty() {
                due = Instant::now() + DELAY;
            }
            {
                let mut model = core.model.write().unwrap();
                for t in &transitions {
                    model.add(t);
                }
                core.version.fetch_add(1, Ordering::AcqRel);
            }
            pending.extend(transitions);
        }
        if !pending.is_empty()
            && (stop
                || (Instant::now() >= retry && (pending.len() >= BATCH || Instant::now() >= due)))
        {
            match save(&mut db, &pending) {
                Ok(decay) => {
                    core.backlog
                        .fetch_sub(pending.len() as u64, Ordering::AcqRel);
                    pending.clear();
                    core.state.store(1, Ordering::Release);
                    if decay {
                        if let Ok(model) = load(&db) {
                            let old = {
                                let mut current = core.model.write().unwrap();
                                let old = std::mem::replace(&mut *current, model);
                                core.version.fetch_add(1, Ordering::AcqRel);
                                old
                            };
                            // Releasing a large old table must not retain the score lock.
                            drop(old);
                        } else {
                            core.state.store(3, Ordering::Release);
                        }
                    }
                }
                Err(_) => {
                    core.state.store(2, Ordering::Release);
                    retry = Instant::now() + Duration::from_secs(10);
                }
            }
        }
        if stop {
            break;
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    fn transition(a: &str, b: &str, w: &str, n: u32) -> Transition {
        Transition {
            earlier: a.into(),
            previous: b.into(),
            word: w.into(),
            times: n,
        }
    }
    #[test]
    fn contextual_counts_are_specific_and_bounded() {
        let mut m = Model::default();
        m.add(&transition("甲", "联系", "张毅", 32));
        assert_eq!(m.confidence("陌生"), 0.);
        assert_eq!(m.confidence("联系"), 0.5);
        assert!(m.probability("甲", "联系", "张毅") > m.probability("甲", "联系", "张译"));
        let row = |s: &str| Row {
            text: s.into(),
            base: -2.,
            dictionary: true,
            words: vec![s.into()],
            weights: vec![-4.],
            eligible: true,
        };
        let rows = [row("张译"), row("张毅")];
        let scores = adjust(&m, "甲", "联系", &rows);
        assert!(scores[1] > scores[0]);
        assert_eq!(adjust(&m, "", "陌生", &rows), vec![-2., -2.]);
        // Sentence-start unigram backoff must not replace ordinary-word frequency learning.
        m.add(&transition("", "", "联系", 100));
        assert_eq!(adjust(&m, "", "", &rows), vec![-2., -2.]);
    }
    #[test]
    fn third_word_context_can_distinguish_the_same_previous_word() {
        let mut m = Model::default();
        m.add(&transition("甲", "联系", "张毅", 32));
        m.add(&transition("乙", "联系", "张译", 32));
        assert!(m.probability("甲", "联系", "张毅") > m.probability("甲", "联系", "张译"));
        assert!(m.probability("乙", "联系", "张译") > m.probability("乙", "联系", "张毅"));
        assert_eq!(m.confidence("联系"), 0.5);
    }
    #[test]
    fn protected_or_different_length_rows_do_not_join_the_word_group() {
        let mut m = Model::default();
        m.add(&transition("", "联系", "张毅", 32));
        let row = |text: &str, eligible| Row {
            text: text.into(),
            base: -4.,
            dictionary: true,
            words: vec![text.into()],
            weights: vec![-4.],
            eligible,
        };
        let rows = [row("张译", true), row("张毅", false), row("张毅", true)];
        assert_eq!(adjust(&m, "", "联系", &rows), vec![-4.; 3]);
        let rows = [row("张译", true), row("张毅先生", true)];
        assert_eq!(adjust(&m, "", "联系", &rows), vec![-4.; 2]);
    }
    #[test]
    fn sqlite_roundtrip_and_background_store() {
        let path = std::env::temp_dir().join(format!(
            "msime-personal-test-{}-{}.sqlite3",
            std::process::id(),
            Instant::now().elapsed().as_nanos()
        ));
        {
            let store = Store::open_shared(path.clone(), vec![]).unwrap();
            let deadline = Instant::now() + Duration::from_secs(5);
            while store.info().1 == "loading" {
                assert!(Instant::now() < deadline);
                std::thread::sleep(Duration::from_millis(5));
            }
            store
                .record(vec![transition("", "联系", "张毅", 2)])
                .unwrap();
        }
        let db = Connection::open(&path).unwrap();
        assert_eq!(load(&db).unwrap().confidence("联系"), 0.2);
        drop(db);
        let _ = std::fs::remove_file(path);
    }

    #[test]
    fn blacklist_matches_visual_bidi_order_without_removing_unrelated_text() {
        let blocked = vec!["保温".into(), "保溫".into()];
        let isolated = "\u{2067}温\u{200f}保\u{2069}";
        let scoped_override = "\u{202e}xy\u{202c}保甲温";
        assert_eq!(blacklist_visual_text(isolated), "保温");
        assert_eq!(blacklist_visual_text(scoped_override), "yx保甲温");
        assert!(matches_blocked(isolated, &blocked));
        assert!(matches_blocked("\u{202e}溫保\u{202c}", &blocked));
        assert!(matches_blocked("保\u{e0100}溫", &blocked));
        assert!(!matches_blocked(scoped_override, &blocked));
        assert!(!matches_blocked("温\u{200e}保", &blocked));
    }

    #[test]
    fn blacklist_removes_restored_rows_and_keeps_safe_history() {
        let unique = std::time::SystemTime::now()
            .duration_since(std::time::UNIX_EPOCH)
            .unwrap()
            .as_nanos();
        let path = std::env::temp_dir().join(format!(
            "msime-blacklist-test-{}-{unique}.sqlite3",
            std::process::id(),
        ));
        let mut db = open_database(&path).unwrap();
        save(
            &mut db,
            &[
                transition("设备", "解析", "报文", 7),
                transition("冷水", "不要", "保溫杯", 100),
                transition("设备", "保", "温", 120),
                transition("保", "温", "控制", 9),
                transition("设备", "保\u{200b}", "温", 6),
                transition("", "设备", "\u{202e}温保\u{202c}", 7),
                transition("", "设备", "温\u{200e}保", 4),
                transition("", "设备", "\u{202d}报文\u{202c}", 4),
                transition("", "隔离", "\u{2067}温\u{200f}保\u{2069}", 9),
                transition("", "设备", "\u{202e}xy\u{202c}保甲温", 4),
            ],
        )
        .unwrap();
        drop(db);

        let blocked = vec!["保温".into(), "保溫".into()];
        {
            let store = Store::open_shared(path.clone(), blocked.clone()).unwrap();
            let shared = Store::open_shared(
                path.clone(),
                vec!["保溫".into(), "保温".into(), "保溫".into()],
            )
            .unwrap();
            assert!(Arc::ptr_eq(&store, &shared));
            assert!(Store::open_shared(path.clone(), vec![]).is_err());
            let deadline = Instant::now() + Duration::from_secs(5);
            while store.info().1 == "loading" {
                assert!(Instant::now() < deadline);
                std::thread::sleep(Duration::from_millis(5));
            }
            assert_eq!(store.info().1, "ready");
            {
                let model = store.core.model.read().unwrap();
                assert_eq!(model.words.total, 28);
                assert!(model.pairs.contains_key("解析"));
                assert!(!model.pairs.contains_key("保"));
                assert!(!model.pairs.contains_key("保\u{200b}"));
                assert!(!model.triples.contains_key("保"));
                assert_eq!(model.pairs["设备"].next.len(), 3);
            }
            store
                .record(vec![
                    transition("设备", "解析", "报文", 2),
                    transition("", "", "保温杯", 2),
                    transition("设备", "保", "溫", 2),
                    transition("保", "温", "控制", 2),
                    transition("", "", "保\u{e0100}溫", 3),
                    transition("", "设备", "\u{202e}溫保\u{202c}", 5),
                    transition("", "设备", "温\u{200e}保", 1),
                    transition("", "设备", "\u{202d}报文\u{202c}", 1),
                    transition("", "隔离", "\u{2067}温\u{200f}保\u{2069}", 9),
                    transition("", "设备", "\u{202e}xy\u{202c}保甲温", 1),
                ])
                .unwrap();
        }

        let db = Connection::open(&path).unwrap();
        let model = load(&db).unwrap();
        assert_eq!(model.words.total, 35);
        assert_eq!(model.pairs["解析"].next["报文"], 9);
        assert_eq!(model.pairs["温"].next["控制"], 11);
        assert_eq!(model.pairs["设备"].next["温\u{200e}保"], 5);
        assert_eq!(model.pairs["设备"].next["\u{202d}报文\u{202c}"], 5);
        assert_eq!(model.pairs["设备"].next["\u{202e}xy\u{202c}保甲温"], 5);
        assert_eq!(model.triples["设备"]["解析"].next["报文"], 9);
        assert_eq!(model.triples[""]["温"].next["控制"], 2);
        assert_eq!(model.triples[""]["设备"].next.len(), 3);
        assert_eq!(model.triples.len(), 2);
        drop(db);
        let _ = std::fs::remove_file(path);
    }
}
