// SPDX-License-Identifier: GPL-3.0-or-later
use std::collections::{BTreeMap, BTreeSet, HashSet};
use std::fmt;

/// Exact-key set behind [`BoundaryIndex`]. Its keys are the collision-free
/// 126-bit encodings built below from dictionary text, not caller-supplied
/// input, so SipHash's hash-flooding resistance buys nothing here — while its
/// cost is paid on every probe. A deterministic multiplicative mix keeps the
/// same membership answers and the same build-to-build behaviour.
#[derive(Default)]
struct BoundaryHasher(u64);
impl std::hash::Hasher for BoundaryHasher {
    fn finish(&self) -> u64 {
        self.0
    }
    fn write(&mut self, bytes: &[u8]) {
        for &byte in bytes {
            self.write_u64(u64::from(byte));
        }
    }
    fn write_u64(&mut self, value: u64) {
        self.0 = (self.0 ^ value).wrapping_mul(0x9e37_79b9_7f4a_7c15);
        self.0 ^= self.0 >> 29;
    }
    fn write_u128(&mut self, value: u128) {
        // Both halves carry distinct text, so fold them before mixing; dropping
        // the high half would alias six-scalar encodings onto shorter ones.
        self.write_u64(value as u64);
        self.write_u64((value >> 64) as u64);
    }
}
type BoundarySet = HashSet<u128, std::hash::BuildHasherDefault<BoundaryHasher>>;

/// Bits in the [`BoundaryIndex`] prefilter. 64 KiB: small enough to stay
/// cache-resident, large enough that the ~184k dictionary words collide rarely.
const BOUNDARY_FILTER_BITS: usize = 1 << 19;

/// Boundary-word lookup: the exact set of two-to-six-scalar word encodings,
/// fronted by a bitset prefilter over the same keys.
///
/// `attests_boundary` probes up to nine encodings per call, and `Decoder`'s
/// profile shows those probes dominating the long-input tail: each one lands on
/// a random slot of a multi-megabyte `HashSet`, so the cost is cache misses, not
/// comparisons. The prefilter answers the common case — the encoding is simply
/// not a word — from one line of a 64 KiB bitset.
///
/// This cannot change any answer: building the filter sets a bit for every member,
/// so a clear bit proves absence and a set bit still consults the exact set.
/// False positives cost one extra exact lookup; there are no false negatives.
#[derive(Debug)]
struct BoundaryIndex {
    filter: Box<[u64]>,
    exact: BoundarySet,
}
impl BoundaryIndex {
    /// Top bits of a multiplicative mix: the encodings differ only in their low
    /// bits (each scalar contributes 21, so six scalars fill 126 bits), and using
    /// the low bits directly would cluster every short word at the bottom.
    fn bit(code: u128) -> (usize, u64) {
        let mixed = ((code as u64) ^ ((code >> 64) as u64)).wrapping_mul(0x9e37_79b9_7f4a_7c15);
        let at = (mixed >> (64 - 19)) as usize;
        (at >> 6, 1 << (at & 63))
    }
    fn build(codes: impl Iterator<Item = u128>) -> Self {
        let mut filter = vec![0u64; BOUNDARY_FILTER_BITS / 64].into_boxed_slice();
        let mut exact = BoundarySet::default();
        for code in codes {
            let (word, mask) = Self::bit(code);
            filter[word] |= mask;
            exact.insert(code);
        }
        Self { filter, exact }
    }
    fn contains(&self, code: u128) -> bool {
        let (word, mask) = Self::bit(code);
        self.filter[word] & mask != 0 && self.exact.contains(&code)
    }
    fn heap_bytes(&self) -> usize {
        self.filter.len() * 8 + (self.exact.capacity() * 8 / 7 + 1) * 17
    }
}
impl Default for BoundaryIndex {
    fn default() -> Self {
        Self::build(std::iter::empty())
    }
}

/// Bits in the [`AdjacencyFilter`] prefilter. Same 64 KiB budget as
/// [`BoundaryIndex`], and enough to keep the shipped lexicon's ~179k distinct
/// internal pairs down to a 28.9% occupancy — measured, along with the 66.5% of
/// real `transition` calls it rejects, in `docs/PERFORMANCE.md` (I16).
const ADJACENCY_FILTER_BITS: usize = 1 << 19;

/// Which `(last scalar of left, first scalar of right)` pairs can occur *inside*
/// a boundary word.
///
/// Every probe [`Dictionary::attests_boundary`] makes joins a suffix of `left` to
/// a prefix of `right`, so the pair straddling that join is always
/// `(left's last scalar, right's first scalar)` — a pair that must occur inside
/// some boundary word for the probe to succeed. Testing that one pair first
/// rejects a false join from a single bit of a resident array instead of walking
/// up to nine encodings, each landing on a random slot of the multi-megabyte
/// exact set below.
///
/// Only a *necessary* condition is tested, and a bit is set for every real
/// internal pair, so a clear bit proves the answer is `false`. Set bits are just
/// false positives that fall through to the unchanged exact probes; there are no
/// false negatives.
#[derive(Debug)]
struct AdjacencyFilter {
    bits: Box<[u64]>,
}
impl AdjacencyFilter {
    /// A `char` scalar is at most 21 bits, so the pair fills 42 bits of one `u64`
    /// with no aliasing. Mixing and taking the *top* 19 bits spreads the low bits
    /// CJK scalars differ in across the whole array; masking the low bits instead
    /// would map every scalar sharing a high bit to the same slot, which is how a
    /// near-useless prefilter looks like a working one.
    fn bit(left: u32, right: u32) -> (usize, u64) {
        let key = (u64::from(left) << 21) | u64::from(right);
        let mixed = key.wrapping_mul(0x9e37_79b9_7f4a_7c15);
        let at = (mixed >> (64 - 19)) as usize;
        (at >> 6, 1 << (at & 63))
    }
    fn build(pairs: impl Iterator<Item = (u32, u32)>) -> Self {
        let mut bits = vec![0u64; ADJACENCY_FILTER_BITS / 64].into_boxed_slice();
        for (left, right) in pairs {
            let (word, mask) = Self::bit(left, right);
            bits[word] |= mask;
        }
        Self { bits }
    }
    /// Sound one-sided test: `false` means the pair occurs inside no boundary
    /// word, so no join crossing it can be attested.
    pub(crate) fn may_contain(&self, left: u32, right: u32) -> bool {
        let (word, mask) = Self::bit(left, right);
        self.bits[word] & mask != 0
    }
    fn heap_bytes(&self) -> usize {
        self.bits.len() * 8
    }
}
impl Default for AdjacencyFilter {
    fn default() -> Self {
        Self::build(std::iter::empty())
    }
}

type ReadingPairSet = HashSet<u64, std::hash::BuildHasherDefault<BoundaryHasher>>;

/// Polyphone-aware adjacent-character index for boundary attestation.
///
/// Packs `(left_char:21, right_char:21, left_syl:9, right_syl:9)` into one
/// collision-free `u64` (60 bits), fronted by a 64 KiB resident bitset filter.
/// Prevents a polyphone reading such as `大(dai)` from inheriting boundary
/// witnesses belonging only to `大(da)` (e.g. `瞪大`, `大涨`, `个大`, `大马`).
#[derive(Debug)]
struct ReadingAdjacency {
    filter: Box<[u64]>,
    exact: ReadingPairSet,
}
impl ReadingAdjacency {
    fn pack(left: u32, right: u32, left_syl: u16, right_syl: u16) -> u64 {
        u64::from(left)
            | (u64::from(right) << 21)
            | (u64::from(left_syl & 0x1ff) << 42)
            | (u64::from(right_syl & 0x1ff) << 51)
    }
    fn bit(key: u64) -> (usize, u64) {
        let mixed = key.wrapping_mul(0x9e37_79b9_7f4a_7c15);
        let at = (mixed >> (64 - 19)) as usize;
        (at >> 6, 1 << (at & 63))
    }
    fn build(pairs: impl Iterator<Item = (u32, u32, u16, u16)>) -> Self {
        let mut filter = vec![0u64; ADJACENCY_FILTER_BITS / 64].into_boxed_slice();
        let mut exact = ReadingPairSet::default();
        for (left, right, left_syl, right_syl) in pairs {
            let key = Self::pack(left, right, left_syl, right_syl);
            let (word, mask) = Self::bit(key);
            filter[word] |= mask;
            exact.insert(key);
        }
        Self { filter, exact }
    }
    fn may_contain(&self, left: u32, right: u32, left_syl: u16, right_syl: u16) -> bool {
        let key = Self::pack(left, right, left_syl, right_syl);
        let (word, mask) = Self::bit(key);
        self.filter[word] & mask != 0
    }
    fn contains(&self, left: u32, right: u32, left_syl: u16, right_syl: u16) -> bool {
        let key = Self::pack(left, right, left_syl, right_syl);
        let (word, mask) = Self::bit(key);
        self.filter[word] & mask != 0 && self.exact.contains(&key)
    }
    fn heap_bytes(&self) -> usize {
        self.filter.len() * 8 + (self.exact.capacity() * 8 / 7 + 1) * 9
    }
}
impl Default for ReadingAdjacency {
    fn default() -> Self {
        Self::build(std::iter::empty())
    }
}

pub const MAX_INPUT_BYTES: usize = 63;
pub const MAX_PINYIN_BYTES: usize = 255;
pub const MAX_TEXT_BYTES: usize = 256;
pub const MAX_CANDIDATES: usize = 9;
pub const MAX_ACTIVE_STATES: usize = 256;
pub const MAX_DICTIONARY_BYTES: usize = 64 * 1024 * 1024;
const MAX_ENTRIES: usize = 250_000;
const FRONTIER: usize = 1024;
/// Bound on the distinct one-letter keys derived from a single word. A word whose
/// unseparated spelling admits more same-cardinality parses than this keeps the
/// first `MAX_INITIAL_KEYS` and is counted in `Dictionary::initials_limited`, so
/// the truncation is reported rather than silently losing recall (review R12).
const MAX_INITIAL_KEYS: usize = 8;
const TERMINAL: u32 = 1 << 31;
const ABBREVIATED: u32 = 1 << 31;
const NONE: u32 = u32::MAX;

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct DictionaryError {
    pub line: usize,
    pub message: &'static str,
}
impl fmt::Display for DictionaryError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        write!(f, "dictionary line {}: {}", self.line, self.message)
    }
}
impl std::error::Error for DictionaryError {}
fn error(message: &'static str) -> DictionaryError {
    DictionaryError { line: 0, message }
}
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum LookupError {
    InvalidInput,
    TooAmbiguous,
}

#[derive(Debug, Clone, Copy)]
struct Entry {
    pinyin: u32,
    text: u32,
    frequency: u32,
    cost: f32,
    pinyin_len: u16,
    text_len: u16,
}
/// Scalar-level facts about one entry's text, packed so `Decoder::transition` can
/// settle a candidate boundary without touching the string pool.
///
/// `transition` is the hottest function in the decoder and almost every call is a
/// miss that ends in `allowed == false`. Deciding that needs the pair's scalars and
/// a handful of "is this text X" predicates, all of which are properties of the
/// entry alone — but reading them from `&str` means two pool slices, a UTF-8 walk
/// per character predicate, and up to ten `str` comparisons for the pronoun frame.
/// Precomputing them here turns that into two indexed loads and a few bit tests
/// (`docs/PERFORMANCE.md`, I16).
#[derive(Debug, Clone, Copy, Default)]
pub(crate) struct EntryMeta {
    pub(crate) first: u32,
    pub(crate) last: u32,
    pub(crate) first_syl: u16,
    pub(crate) last_syl: u16,
    flags: u16,
    pub(crate) suffix_score: u8,
    pub(crate) prefix_score: u8,
}
impl EntryMeta {
    /// Text is a single Unicode scalar, i.e. `a_single` / `b_single`.
    pub(crate) const SINGLE: u16 = 1 << 0;
    /// Text is one of the pronoun frame's members.
    pub(crate) const PRONOUN: u16 = 1 << 1;
    /// Text is one of the terminal particles `吧吗呢啊呀`.
    pub(crate) const PARTICLE: u16 = 1 << 2;
    /// Text is exactly `的`.
    pub(crate) const DE: u16 = 1 << 3;
    /// Text starts with `不` (necessary for `b.strip_prefix('不') == Some(a)`).
    pub(crate) const STU_PREFIX: u16 = 1 << 4;
    /// Text ends with `不` (necessary for `a.strip_suffix('不') == Some(b)`).
    pub(crate) const STU_SUFFIX: u16 = 1 << 5;
    /// Reading-verified extended terminal modal particles (`嘛啦哦哇呗哈呐哟嘞么喽`).
    pub(crate) const EXT_PARTICLE: u16 = 1 << 6;
    /// Reading-verified structural particles (`地(de)`, `得(de)`, `之(zhi)`, `所(suo)`).
    pub(crate) const STRUCTURAL: u16 = 1 << 7;
    /// Reading-verified aspect/resultative particles (`了(le)`, `着(zhe)`, `过(guo)`, `完`, `掉`, `住`).
    pub(crate) const ASPECT: u16 = 1 << 8;
    /// Reading-verified high-frequency function/glue words (adverbs, prepositions, conjunctions, copula).
    pub(crate) const GLUE_FUNC: u16 = 1 << 9;
    /// Reading-verified demonstratives and numerals preceding classifiers.
    pub(crate) const DEMO_NUM: u16 = 1 << 10;
    /// Reading-verified common Chinese classifiers.
    pub(crate) const CLASSIFIER: u16 = 1 << 11;
    /// Reading-verified productive monosyllabic verbs.
    pub(crate) const CORE_VERB: u16 = 1 << 12;
    /// Text starts with `没` (necessary for `b.strip_prefix('没') == Some(a)`).
    pub(crate) const MEI_PREFIX: u16 = 1 << 13;
    /// Text ends with `没` (necessary for `a.strip_suffix('没') == Some(b)`).
    pub(crate) const MEI_SUFFIX: u16 = 1 << 14;
    /// Reading-verified resultative complements and degree adjectives (`扁透通清懂冷晚干凉...`).
    pub(crate) const RESULT_COMP: u16 = 1 << 15;
    pub(crate) fn has(self, flag: u16) -> bool {
        self.flags & flag != 0
    }
    pub(crate) fn has_any(self, mask: u16) -> bool {
        self.flags & mask != 0
    }
    pub(crate) fn is_single(self) -> bool {
        self.has(Self::SINGLE)
    }
}
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct Candidate<'a> {
    pub pinyin: &'a str,
    pub text: &'a str,
    pub frequency: u32,
}
#[derive(Debug, Default)]
struct BuildNode {
    edges: BTreeMap<u8, usize>,
    terminals: Vec<u32>,
}
#[derive(Debug, Clone, Copy)]
struct Node {
    edge_start: u32,
    term_start: u32,
    best: u32,
    edge_len: u16,
    term_len: u16,
    shortcut_start: u32,
    shortcut_len: u16,
}
#[derive(Debug, Clone, Copy)]
struct Edge {
    label: u8,
    target: u32,
}
#[derive(Debug)]
struct InitialGroup {
    key_start: u32,
    word_start: u32,
    word_len: u32,
    key_len: u8,
}
#[derive(Debug, Clone, Copy, Default)]
pub struct Candidates {
    ids: [u32; MAX_CANDIDATES],
    len: usize,
}
impl Candidates {
    pub(crate) fn id(&self, index: usize) -> u32 {
        self.ids[index]
    }
    pub fn len(&self) -> usize {
        self.len
    }
    pub fn is_empty(&self) -> bool {
        self.len == 0
    }
    pub fn get<'a>(&self, dictionary: &'a Dictionary, index: usize) -> Option<Candidate<'a>> {
        (index < self.len).then(|| dictionary.entry(self.ids[index]))
    }
}

/// Entries are ordered by frequency/text/pronunciation. Rank is thus a compact ID.
/// UTF-8 strings live in one pool; terminals retain ALL homophones, not just nine.
#[derive(Debug)]
pub struct Dictionary {
    entries: Vec<Entry>,
    nodes: Vec<Node>,
    edges: Vec<Edge>,
    terminals: Vec<u32>,
    pool: String,
    total_frequency: f64,
    shortcuts: Vec<u32>,
    text_index: Vec<u32>,
    boundary_words: BoundaryIndex,
    /// Scalar pairs that occur inside a boundary word; see [`AdjacencyFilter`].
    adjacency: AdjacencyFilter,
    /// Polyphone-verified `(char, char, syl, syl)` pairs occurring inside boundary words.
    reading_adjacency: ReadingAdjacency,
    /// Bitset of canonical syllables that have at least one single-character entry.
    single_char_syllables: [u64; 8],
    /// Per-entry scalar facts; see [`EntryMeta`]. Same length as `entries`.
    meta: Vec<EntryMeta>,
    max_letters: usize,
    max_single_letters: usize,
    single_has_sep: bool,
    initials_keys: String,
    initials_groups: Vec<InitialGroup>,
    initials_words: Vec<u32>,
    /// Words whose initial keys had to be truncated by [`MAX_INITIAL_KEYS`]. These
    /// stay reachable through the normal trie/full-pinyin paths; only the strict
    /// one-letter lane is incomplete for them, and this count is the marker that
    /// keeps that loss reportable instead of silent (review R12).
    initials_limited: usize,
}
impl Dictionary {
    /// Every distinct one-letter-per-character key a word can be reached by.
    ///
    /// A spelling with explicit apostrophes has exactly one reading. An
    /// unseparated spelling can have several *same-cardinality* readings whose
    /// first letters differ (`xiangang` -> both `xa` and `xg`), so indexing only
    /// one of them silently drops the word from the other query. Every reading is
    /// indexed here, bounded by [`MAX_INITIAL_KEYS`]; the return value counts how
    /// many words had to be truncated, which is reported instead of hidden.
    ///
    /// Dictionary-initialization only, bounded by the 255-byte canonical spelling
    /// limit rather than the 63-byte input limit.
    fn word_initial_keys(spelling: &str, count: usize, keys: &mut Vec<String>) -> bool {
        keys.clear();
        let bytes = spelling.as_bytes();
        let separated: Vec<&str> = spelling.split('\'').collect();
        if separated.len() == count && separated.iter().all(|p| crate::syllables::contains(p)) {
            let mut key = String::with_capacity(count);
            for part in &separated {
                key.push(char::from(part.as_bytes()[0]));
            }
            keys.push(key);
            return false;
        }
        // Bounded reachability: reachable[r][at] holds when the suffix from `at`
        // parses into exactly `r` syllables. This replaces the former single-path
        // table, which committed to one reading and lost the others.
        let stride = bytes.len() + 1;
        let mut reachable = vec![false; (count + 1) * stride];
        reachable[bytes.len()] = true;
        for remaining in 1..=count {
            for at in (0..bytes.len()).rev() {
                if bytes[at] == b'\'' {
                    continue;
                }
                for end in (at + 1..=(at + 6).min(bytes.len())).rev() {
                    let next = end + usize::from(bytes.get(end) == Some(&b'\''));
                    if reachable[(remaining - 1) * stride + next]
                        && crate::syllables::contains(&spelling[at..end])
                    {
                        reachable[remaining * stride + at] = true;
                        break;
                    }
                }
            }
        }
        if !reachable[count * stride] {
            return false;
        }
        // Depth-first over reachable readings only, so dead ends cost nothing.
        // The visited-state budget keeps the walk linear in the spelling even for a
        // pathological number of readings; spending it is itself a reported
        // truncation rather than a silent one (review R12).
        let mut limited = false;
        let mut budget = MAX_INITIAL_KEYS * 64;
        let mut stack = vec![(0usize, count, String::new())];
        while let Some((at, remaining, key)) = stack.pop() {
            if keys.len() == MAX_INITIAL_KEYS || budget == 0 {
                // The stack may still hold further readings; that is the truncation
                // the caller has to count and report (review R12).
                limited = true;
                break;
            }
            budget -= 1;
            if remaining == 0 {
                if at == bytes.len() && !keys.contains(&key) {
                    keys.push(key);
                }
                continue;
            }
            if bytes.get(at) == Some(&b'\'') {
                continue;
            }
            for end in (at + 1..=(at + 6).min(bytes.len())).rev() {
                let next = end + usize::from(bytes.get(end) == Some(&b'\''));
                if !reachable[(remaining - 1) * stride + next]
                    || !crate::syllables::contains(&spelling[at..end])
                {
                    continue;
                }
                let mut child = key.clone();
                child.push(char::from(bytes[at]));
                stack.push((next, remaining - 1, child));
            }
        }
        limited
    }
    // Immutable, complete terminal groups for one-letter-per-character queries.
    // Unlike the bounded ambiguous trie search, this cannot discard rare words
    // before the session sees them. The serialized dictionary remains unchanged.
    fn build_initials(&mut self) {
        let mut groups: BTreeMap<String, Vec<u32>> = BTreeMap::new();
        let mut keys = Vec::new();
        for id in 0..self.entries.len() as u32 {
            let word = self.entry(id);
            let count = word.text.chars().count();
            if !(2..=MAX_INPUT_BYTES).contains(&count) {
                continue;
            }
            if Self::word_initial_keys(word.pinyin, count, &mut keys) {
                self.initials_limited += 1;
            }
            for key in &keys {
                groups.entry(key.clone()).or_default().push(id);
            }
        }
        self.initials_keys
            .reserve_exact(groups.keys().map(String::len).sum());
        self.initials_groups.reserve_exact(groups.len());
        self.initials_words
            .reserve_exact(groups.values().map(Vec::len).sum());
        for (key, words) in groups {
            self.initials_groups.push(InitialGroup {
                key_start: self.initials_keys.len() as u32,
                key_len: key.len() as u8,
                word_start: self.initials_words.len() as u32,
                word_len: words.len() as u32,
            });
            self.initials_keys.push_str(&key);
            self.initials_words.extend(words);
        }
    }
    pub(crate) fn initials_range(&self, input: &str) -> Option<(u32, u32, u8)> {
        // Explicit separators preserve a digraph syllable such as zh'r'm.
        // Only separated single heads (s's'd'd) qualify for this strict lane.
        let separated = input.trim_end_matches('\'');
        if separated.contains('\'') && separated.split('\'').any(|p| p.len() != 1) {
            return None;
        }
        let syllables = crate::syllables::count_spelling(input);
        if !input
            .bytes()
            .all(|b| b == b'\'' || b"abcdefghjklmnopqrstwxyz".contains(&b))
            || syllables == Some(1)
            // Preserve complete full pinyin; a/e/o are otherwise valid heads
            // for zero-onset syllables (for example ai'qing'dian'ying -> aqdy).
            || (input.bytes().any(|b| b"aeo".contains(&b)) && syllables.is_some())
        {
            return None;
        }
        let index = self
            .initials_groups
            .binary_search_by(|group| {
                let start = group.key_start as usize;
                self.initials_keys.as_bytes()[start..start + group.key_len as usize]
                    .iter()
                    .copied()
                    .cmp(input.bytes().filter(|&b| b != b'\''))
            })
            .ok()?;
        let group = &self.initials_groups[index];
        Some((
            group.word_start,
            group.word_start + group.word_len,
            group.key_len,
        ))
    }
    pub(crate) fn initials_word(&self, index: u32) -> u32 {
        self.initials_words[index as usize]
    }
    pub fn from_tsv(source: &str) -> Result<Self, DictionaryError> {
        if source.len() > MAX_DICTIONARY_BYTES {
            return Err(error("file exceeds 64 MiB"));
        }
        let mut rows = Vec::new();
        let mut seen = BTreeSet::new();
        for (index, line) in source.lines().enumerate() {
            if line.is_empty() || line.starts_with('#') {
                continue;
            }
            let fail = |message| DictionaryError {
                line: index + 1,
                message,
            };
            let fields: Vec<_> = line.split('\t').collect();
            if fields.len() != 3 {
                return Err(fail("expected three tab-separated fields"));
            }
            let pinyin = fields[0];
            let text = fields[1];
            if !valid_pinyin(pinyin)
                || pinyin.is_empty()
                || pinyin.ends_with('\'')
                || pinyin.bytes().any(|b| b.is_ascii_uppercase())
            {
                return Err(fail("invalid canonical pinyin"));
            }
            if text.is_empty() || text.len() > MAX_TEXT_BYTES || text.chars().any(char::is_control)
            {
                return Err(fail(
                    "text must be 1..256 UTF-8 bytes without control characters",
                ));
            }
            let frequency = fields[2]
                .parse::<u32>()
                .ok()
                .filter(|&f| f > 0)
                .ok_or_else(|| fail("frequency must be a positive u32"))?;
            if !seen.insert((pinyin, text)) {
                return Err(fail("duplicate pinyin/text pair"));
            }
            if rows.len() == MAX_ENTRIES {
                return Err(fail("too many entries (maximum 250000)"));
            }
            rows.push((pinyin, text, frequency));
        }
        if rows.is_empty() {
            return Err(error("empty dictionary"));
        }
        rows.sort_unstable_by(|a, b| b.2.cmp(&a.2).then(a.1.cmp(b.1)).then(a.0.cmp(b.0)));
        let pool_bytes: usize = rows.iter().map(|r| r.0.len() + r.1.len()).sum();
        // The v2 image uses 20 bytes per entry (entry + terminal), 28 per
        // node (node + edge + delimiter), pool bytes, and a net 28-byte header.
        let fixed = 28 + rows.len() * 20 + pool_bytes;
        let node_budget = MAX_DICTIONARY_BYTES
            .checked_sub(fixed)
            .ok_or_else(|| error("compiled dictionary exceeds 64 MiB"))?
            / 28;
        if node_budget == 0 {
            return Err(error("compiled dictionary exceeds 64 MiB"));
        }
        let mut build = vec![BuildNode::default()];
        let mut result = Self {
            entries: Vec::with_capacity(rows.len()),
            nodes: Vec::new(),
            edges: Vec::new(),
            terminals: Vec::new(),
            pool: String::new(),
            total_frequency: 0.0,
            shortcuts: Vec::new(),
            text_index: Vec::new(),
            boundary_words: BoundaryIndex::default(),
            adjacency: AdjacencyFilter::default(),
            reading_adjacency: ReadingAdjacency::default(),
            single_char_syllables: [0; 8],
            meta: Vec::new(),
            max_letters: 0,
            max_single_letters: 0,
            single_has_sep: false,
            initials_keys: String::new(),
            initials_groups: Vec::new(),
            initials_words: Vec::new(),
            initials_limited: 0,
        };
        result
            .pool
            .reserve_exact(rows.iter().map(|r| r.0.len() + r.1.len()).sum());
        for (id, (pinyin, text, frequency)) in rows.into_iter().enumerate() {
            let pinyin_offset = result.pool.len() as u32;
            result.pool.push_str(pinyin);
            let text_offset = result.pool.len() as u32;
            result.pool.push_str(text);
            result.entries.push(Entry {
                pinyin: pinyin_offset,
                text: text_offset,
                frequency,
                cost: 0.0,
                pinyin_len: pinyin.len() as u16,
                text_len: text.len() as u16,
            });
            result.total_frequency += f64::from(frequency);
            let mut node = 0;
            for label in pinyin.bytes() {
                node = if let Some(&next) = build[node].edges.get(&label) {
                    next
                } else {
                    let next = build.len();
                    if next == node_budget {
                        return Err(error("compiled dictionary exceeds 64 MiB"));
                    }
                    build.push(BuildNode::default());
                    build[node].edges.insert(label, next);
                    next
                };
            }
            build[node].terminals.push(id as u32);
        }
        result.nodes.reserve_exact(build.len());
        result.edges.reserve_exact(build.len() - 1);
        result
            .terminals
            .reserve_exact(result.entries.len() + build.len());
        for node in build {
            if node.terminals.len() > u16::MAX as usize {
                return Err(error("too many homophones"));
            }
            let edge_start = result.edges.len() as u32;
            let edge_len = node.edges.len() as u16;
            result
                .edges
                .extend(node.edges.into_iter().map(|(label, target)| Edge {
                    label,
                    target: target as u32,
                }));
            let term_start = result.terminals.len() as u32;
            let term_len = node.terminals.len() as u16;
            result.terminals.extend(node.terminals);
            result.terminals.push(NONE);
            result.nodes.push(Node {
                edge_start,
                edge_len,
                term_start,
                term_len,
                best: NONE,
                shortcut_start: 0,
                shortcut_len: 0,
            });
        }
        for entry in &mut result.entries {
            entry.cost =
                (result.total_frequency.ln() - f64::from(entry.frequency).ln() + 1.0) as f32;
        }
        for index in (0..result.nodes.len()).rev() {
            let node = result.nodes[index];
            let mut best = result.terminals[node.term_start as usize];
            for edge in result.edges_for(node) {
                best = best.min(result.nodes[edge.target as usize].best);
            }
            result.nodes[index].best = best;
        }
        result.build_shortcuts();
        Ok(result)
    }
    // Derived indices deliberately leave the validated v1 on-disk format intact.
    // Each first-letter node points to legal syllable ends within that syllable.
    fn build_shortcuts(&mut self) {
        let _ = crate::language::links();
        self.build_initials();
        let mut text_index: Vec<_> = (0..self.entries.len() as u32).collect();
        text_index
            .sort_unstable_by(|&a, &b| self.entry(a).text.cmp(self.entry(b).text).then(a.cmp(&b)));
        self.text_index = text_index;
        // Collision-free encoding of up to six Unicode scalars, including their
        // length (each digit is scalar+1). This immutable derived index avoids
        // repeated UTF-8 binary searches for every decoder boundary.
        self.boundary_words =
            BoundaryIndex::build((0..self.entries.len() as u32).filter_map(|id| {
                let mut code = 0u128;
                let mut count = 0;
                for c in self.entry(id).text.chars() {
                    count += 1;
                    if count > 6 {
                        return None;
                    }
                    code = (code << 21) | u128::from(u32::from(c) + 1);
                }
                (count >= 2).then_some(code)
            }));
        // Scalar pairs that occur *inside* a boundary word, i.e. every adjacent
        // pair except one straddling the whole word's own ends. Also build the
        // polyphone-aware reading adjacency index and empirical affix counts for
        // productive single-character prefixes and suffixes.
        let mut reading_pairs = Vec::new();
        let mut prefix_counts: std::collections::HashMap<
            u64,
            u32,
            std::hash::BuildHasherDefault<BoundaryHasher>,
        > = std::collections::HashMap::default();
        let mut suffix_counts: std::collections::HashMap<
            u64,
            u32,
            std::hash::BuildHasherDefault<BoundaryHasher>,
        > = std::collections::HashMap::default();
        let mut single_syl_bits = [0u64; 8];
        let mut max_single_letters = 0usize;
        let mut single_has_sep = false;
        self.adjacency = {
            let mut pairs = Vec::new();
            let mut chars = [0u32; 6];
            let mut syls = [u16::MAX; 6];
            for id in 0..self.entries.len() as u32 {
                let entry = self.entry(id);
                let mut len = 0;
                for c in entry.text.chars() {
                    if len == chars.len() {
                        len = 0;
                        break;
                    }
                    chars[len] = u32::from(c);
                    len += 1;
                }
                if len == 1 {
                    let letters = entry.pinyin.bytes().filter(|&b| b != b'\'').count();
                    max_single_letters = max_single_letters.max(letters);
                    single_has_sep |= entry.pinyin.as_bytes().contains(&b'\'');
                    if let Some(sid) = crate::syllables::index(entry.pinyin) {
                        single_syl_bits[(sid >> 6) as usize] |= 1u64 << (sid & 63);
                    }
                    continue;
                }
                if len >= 2 {
                    for at in 0..len - 1 {
                        pairs.push((chars[at], chars[at + 1]));
                    }
                    let mut sc = 0;
                    let mut all_valid = true;
                    for part in entry.pinyin.split('\'') {
                        if sc >= len {
                            all_valid = false;
                            break;
                        }
                        if let Some(sid) = crate::syllables::index(part) {
                            syls[sc] = sid;
                            sc += 1;
                        } else {
                            all_valid = false;
                            break;
                        }
                    }
                    if all_valid && sc == len {
                        for at in 0..len - 1 {
                            reading_pairs.push((chars[at], chars[at + 1], syls[at], syls[at + 1]));
                        }
                        let pre_key = (u64::from(chars[0]) << 9) | u64::from(syls[0]);
                        *prefix_counts.entry(pre_key).or_insert(0) += 1;
                        let suf_key = (u64::from(chars[len - 1]) << 9) | u64::from(syls[len - 1]);
                        *suffix_counts.entry(suf_key).or_insert(0) += 1;
                    }
                }
            }
            AdjacencyFilter::build(pairs.into_iter())
        };
        self.reading_adjacency = ReadingAdjacency::build(reading_pairs.into_iter());
        self.single_char_syllables = single_syl_bits;
        self.max_single_letters = max_single_letters;
        self.single_has_sep = single_has_sep;
        // Per-entry scalar and phonological facts, derived once. Reading-verified
        // flags keep polyphones (e.g. `大(dai)`, `地(di)`, `都(du)`, `了(liao)`)
        // from firing grammar frames on the wrong pronunciation.
        let mei_syl = crate::syllables::index("mei").unwrap_or(u16::MAX);
        self.meta = (0..self.entries.len() as u32)
            .map(|id| {
                let entry = self.entry(id);
                let text = entry.text;
                let pinyin = entry.pinyin;
                let first_part = pinyin.split('\'').next().unwrap_or("");
                let last_part = pinyin.rsplit('\'').next().unwrap_or("");
                let first_syl = crate::syllables::index(first_part).unwrap_or(u16::MAX);
                let last_syl = crate::syllables::index(last_part).unwrap_or(u16::MAX);
                let first = text.chars().next().map_or(u32::MAX, u32::from);
                let last = text.chars().next_back().map_or(u32::MAX, u32::from);
                let single = text.chars().nth(1).is_none();
                let mut flags = 0u16;
                if single {
                    flags |= EntryMeta::SINGLE;
                }
                if matches!(
                    text,
                    "我" | "你" | "他" | "她" | "它" | "我们" | "你们" | "他们" | "她们" | "它们"
                ) {
                    flags |= EntryMeta::PRONOUN;
                }
                if matches!(text, "吧" | "吗" | "呢" | "啊" | "呀") {
                    flags |= EntryMeta::PARTICLE;
                }
                if text == "的" {
                    flags |= EntryMeta::DE;
                }
                if text.starts_with('不') {
                    flags |= EntryMeta::STU_PREFIX;
                }
                if text.ends_with('不') {
                    flags |= EntryMeta::STU_SUFFIX;
                }
                if text.starts_with('没') && first_syl == mei_syl {
                    flags |= EntryMeta::MEI_PREFIX;
                }
                if text.ends_with('没') && last_syl == mei_syl {
                    flags |= EntryMeta::MEI_SUFFIX;
                }
                let mut suffix_score = 0u8;
                let mut prefix_score = 0u8;
                if single && first_syl != u16::MAX {
                    if matches!(
                        (text, pinyin),
                        ("嘛", "ma")
                            | ("啦", "la")
                            | ("哦", "o")
                            | ("哇", "wa")
                            | ("咯", "lo")
                            | ("呗", "bei")
                            | ("哈", "ha")
                            | ("呐", "na")
                            | ("哟", "yo")
                            | ("嘞", "lei")
                            | ("么", "me")
                            | ("喽", "lou")
                    ) {
                        flags |= EntryMeta::EXT_PARTICLE;
                    }
                    if matches!(
                        (text, pinyin),
                        ("地", "de") | ("得", "de") | ("之", "zhi") | ("所", "suo")
                    ) {
                        flags |= EntryMeta::STRUCTURAL;
                    }
                    if matches!(
                        (text, pinyin),
                        ("了", "le")
                            | ("着", "zhe")
                            | ("过", "guo")
                            | ("掉", "diao")
                            | ("住", "zhu")
                    ) {
                        flags |= EntryMeta::ASPECT;
                    }
                    if matches!(
                        (text, pinyin),
                        ("不", "bu")
                            | ("没", "mei")
                            | ("有", "you")
                            | ("在", "zai")
                            | ("是", "shi")
                            | ("就", "jiu")
                            | ("都", "dou")
                            | ("也", "ye")
                            | ("还", "hai")
                            | ("很", "hen")
                            | ("太", "tai")
                            | ("更", "geng")
                            | ("最", "zui")
                            | ("只", "zhi")
                            | ("才", "cai")
                            | ("又", "you")
                            | ("再", "zai")
                            | ("已", "yi")
                            | ("正", "zheng")
                            | ("会", "hui")
                            | ("能", "neng")
                            | ("要", "yao")
                            | ("可", "ke")
                            | ("该", "gai")
                            | ("把", "ba")
                            | ("被", "bei")
                            | ("让", "rang")
                            | ("给", "gei")
                            | ("跟", "gen")
                            | ("和", "he")
                            | ("与", "yu")
                            | ("对", "dui")
                            | ("向", "xiang")
                            | ("往", "wang")
                            | ("从", "cong")
                            | ("到", "dao")
                            | ("比", "bi")
                            | ("按", "an")
                            | ("照", "zhao")
                            | ("用", "yong")
                            | ("以", "yi")
                            | ("为", "wei")
                            | ("而", "er")
                            | ("但", "dan")
                            | ("却", "que")
                            | ("并", "bing")
                            | ("或", "huo")
                            | ("如", "ru")
                            | ("若", "ruo")
                            | ("像", "xiang")
                            | ("这", "zhe")
                            | ("那", "na")
                            | ("哪", "na")
                            | ("谁", "shei")
                            | ("谁", "shui")
                            | ("多", "duo")
                            | ("少", "shao")
                            | ("大", "da")
                            | ("小", "xiao")
                            | ("新", "xin")
                            | ("老", "lao")
                            | ("高", "gao")
                            | ("低", "di")
                            | ("好", "hao")
                            | ("快", "kuai")
                            | ("慢", "man")
                            | ("先", "xian")
                            | ("刚", "gang")
                            | ("别", "bie")
                            | ("非", "fei")
                            | ("无", "wu")
                            | ("全", "quan")
                            | ("半", "ban")
                            | ("双", "shuang")
                            | ("单", "dan")
                            | ("超", "chao")
                            | ("微", "wei")
                            | ("反", "fan")
                            | ("跨", "kua")
                            | ("纯", "chun")
                            | ("零", "ling")
                            | ("热", "re")
                            | ("冷", "leng")
                            | ("真", "zhen")
                            | ("假", "jia")
                            | ("自", "zi")
                            | ("互", "hu")
                            | ("共", "gong")
                            | ("同", "tong")
                            | ("分", "fen")
                            | ("独", "du")
                            | ("专", "zhuan")
                            | ("预", "yu")
                            | ("重", "chong")
                            | ("总", "zong")
                            | ("副", "fu")
                            | ("主", "zhu")
                    ) {
                        flags |= EntryMeta::GLUE_FUNC;
                    }
                    if matches!(
                        (text, pinyin),
                        ("一", "yi")
                            | ("两", "liang")
                            | ("二", "er")
                            | ("三", "san")
                            | ("四", "si")
                            | ("五", "wu")
                            | ("六", "liu")
                            | ("七", "qi")
                            | ("八", "ba")
                            | ("九", "jiu")
                            | ("十", "shi")
                            | ("几", "ji")
                            | ("每", "mei")
                            | ("各", "ge")
                            | ("某", "mou")
                            | ("这", "zhe")
                            | ("那", "na")
                            | ("哪", "na")
                            | ("上", "shang")
                            | ("下", "xia")
                            | ("前", "qian")
                            | ("后", "hou")
                            | ("头", "tou")
                            | ("另", "ling")
                            | ("满", "man")
                            | ("整", "zheng")
                            | ("半", "ban")
                            | ("全", "quan")
                    ) {
                        flags |= EntryMeta::DEMO_NUM;
                    }
                    if matches!(
                        (text, pinyin),
                        ("个", "ge")
                            | ("次", "ci")
                            | ("件", "jian")
                            | ("条", "tiao")
                            | ("张", "zhang")
                            | ("本", "ben")
                            | ("台", "tai")
                            | ("辆", "liang")
                            | ("架", "jia")
                            | ("艘", "sou")
                            | ("列", "lie")
                            | ("座", "zuo")
                            | ("栋", "dong")
                            | ("间", "jian")
                            | ("套", "tao")
                            | ("床", "chuang")
                            | ("杯", "bei")
                            | ("碗", "wan")
                            | ("盘", "pan")
                            | ("瓶", "ping")
                            | ("罐", "guan")
                            | ("盒", "he")
                            | ("箱", "xiang")
                            | ("袋", "dai")
                            | ("包", "bao")
                            | ("把", "ba")
                            | ("根", "gen")
                            | ("支", "zhi")
                            | ("枝", "zhi")
                            | ("只", "zhi")
                            | ("头", "tou")
                            | ("匹", "pi")
                            | ("群", "qun")
                            | ("双", "shuang")
                            | ("对", "dui")
                            | ("副", "fu")
                            | ("幅", "fu")
                            | ("面", "mian")
                            | ("块", "kuai")
                            | ("片", "pian")
                            | ("层", "ceng")
                            | ("段", "duan")
                            | ("节", "jie")
                            | ("句", "ju")
                            | ("首", "shou")
                            | ("篇", "pian")
                            | ("页", "ye")
                            | ("行", "hang")
                            | ("版", "ban")
                            | ("期", "qi")
                            | ("届", "jie")
                            | ("批", "pi")
                            | ("组", "zu")
                            | ("类", "lei")
                            | ("种", "zhong")
                            | ("款", "kuan")
                            | ("样", "yang")
                            | ("项", "xiang")
                            | ("步", "bu")
                            | ("道", "dao")
                            | ("门", "men")
                            | ("场", "chang")
                            | ("局", "ju")
                            | ("轮", "lun")
                            | ("圈", "quan")
                            | ("趟", "tang")
                            | ("遍", "bian")
                            | ("回", "hui")
                            | ("番", "fan")
                            | ("顿", "dun")
                            | ("阵", "zhen")
                            | ("声", "sheng")
                            | ("口", "kou")
                            | ("眼", "yan")
                            | ("手", "shou")
                            | ("脚", "jiao")
                            | ("份", "fen")
                            | ("笔", "bi")
                            | ("单", "dan")
                            | ("户", "hu")
                            | ("家", "jia")
                            | ("位", "wei")
                            | ("名", "ming")
                            | ("员", "yuan")
                            | ("棵", "ke")
                            | ("株", "zhu")
                            | ("朵", "duo")
                            | ("颗", "ke")
                            | ("粒", "li")
                            | ("滴", "di")
                            | ("丝", "si")
                            | ("缕", "lv")
                            | ("束", "shu")
                            | ("串", "chuan")
                            | ("堆", "dui")
                            | ("排", "pai")
                            | ("队", "dui")
                            | ("天", "tian")
                            | ("日", "ri")
                            | ("年", "nian")
                            | ("月", "yue")
                            | ("周", "zhou")
                            | ("岁", "sui")
                            | ("点", "dian")
                            | ("分", "fen")
                            | ("秒", "miao")
                            | ("度", "du")
                            | ("级", "ji")
                            | ("倍", "bei")
                            | ("成", "cheng")
                            | ("元", "yuan")
                            | ("角", "jiao")
                            | ("毛", "mao")
                            | ("斤", "jin")
                            | ("两", "liang")
                            | ("克", "ke")
                            | ("吨", "dun")
                            | ("米", "mi")
                            | ("尺", "chi")
                            | ("寸", "cun")
                            | ("里", "li")
                            | ("亩", "mu")
                            | ("升", "sheng")
                    ) {
                        flags |= EntryMeta::CLASSIFIER;
                    }
                    if matches!(
                        (text, pinyin),
                        ("来", "lai")
                            | ("去", "qu")
                            | ("看", "kan")
                            | ("找", "zhao")
                            | ("买", "mai")
                            | ("卖", "mai")
                            | ("吃", "chi")
                            | ("喝", "he")
                            | ("带", "dai")
                            | ("加", "jia")
                            | ("减", "jian")
                            | ("放", "fang")
                            | ("拿", "na")
                            | ("做", "zuo")
                            | ("写", "xie")
                            | ("读", "du")
                            | ("念", "nian")
                            | ("学", "xue")
                            | ("教", "jiao")
                            | ("开", "kai")
                            | ("关", "guan")
                            | ("点", "dian")
                            | ("按", "an")
                            | ("换", "huan")
                            | ("改", "gai")
                            | ("发", "fa")
                            | ("收", "shou")
                            | ("查", "cha")
                            | ("测", "ce")
                            | ("修", "xiu")
                            | ("删", "shan")
                            | ("添", "tian")
                            | ("填", "tian")
                            | ("选", "xuan")
                            | ("留", "liu")
                            | ("等", "deng")
                            | ("想", "xiang")
                            | ("帮", "bang")
                            | ("请", "qing")
                            | ("问", "wen")
                            | ("答", "da")
                            | ("送", "song")
                            | ("接", "jie")
                            | ("借", "jie")
                            | ("还", "huan")
                            | ("退", "tui")
                            | ("补", "bu")
                            | ("穿", "chuan")
                            | ("戴", "dai")
                            | ("洗", "xi")
                            | ("切", "qie")
                            | ("装", "zhuang")
                            | ("挂", "gua")
                            | ("贴", "tie")
                            | ("刷", "shua")
                            | ("擦", "ca")
                            | ("扫", "sao")
                            | ("烤", "kao")
                            | ("煮", "zhu")
                            | ("炒", "chao")
                            | ("泡", "pao")
                            | ("倒", "dao")
                            | ("压", "ya")
                            | ("拉", "la")
                            | ("推", "tui")
                            | ("提", "ti")
                            | ("搬", "ban")
                            | ("坐", "zuo")
                            | ("站", "zhan")
                            | ("睡", "shui")
                            | ("走", "zou")
                            | ("跑", "pao")
                            | ("飞", "fei")
                            | ("停", "ting")
                            | ("转", "zhuan")
                            | ("打", "da")
                            | ("拍", "pai")
                            | ("拆", "chai")
                            | ("建", "jian")
                            | ("存", "cun")
                            | ("取", "qu")
                            | ("付", "fu")
                            | ("锁", "suo")
                            | ("盖", "gai")
                            | ("封", "feng")
                            | ("折", "zhe")
                            | ("剪", "jian")
                            | ("缝", "feng")
                            | ("涂", "tu")
                            | ("画", "hua")
                            | ("录", "lu")
                            | ("播", "bo")
                            | ("唱", "chang")
                            | ("跳", "tiao")
                            | ("游", "you")
                            | ("骑", "qi")
                            | ("养", "yang")
                            | ("种", "zhong")
                            | ("防", "fang")
                            | ("护", "hu")
                            | ("治", "zhi")
                            | ("救", "jiu")
                            | ("管", "guan")
                            | ("控", "kong")
                            | ("核", "he")
                            | ("验", "yan")
                            | ("算", "suan")
                            | ("排", "pai")
                            | ("合", "he")
                            | ("连", "lian")
                            | ("断", "duan")
                            | ("挡", "dang")
                            | ("避", "bi")
                            | ("躲", "duo")
                            | ("追", "zhui")
                            | ("赶", "gan")
                            | ("陪", "pei")
                            | ("进", "jin")
                            | ("出", "chu")
                            | ("回", "hui")
                            | ("上", "shang")
                            | ("下", "xia")
                            | ("起", "qi")
                            | ("落", "luo")
                            | ("升", "sheng")
                            | ("降", "jiang")
                            | ("涨", "zhang")
                            | ("跌", "die")
                            | ("赢", "ying")
                            | ("输", "shu")
                            | ("怕", "pa")
                            | ("爱", "ai")
                            | ("懂", "dong")
                            | ("敢", "gan")
                            | ("愿", "yuan")
                            | ("肯", "ken")
                            | ("忘", "wang")
                            | ("记", "ji")
                            | ("认", "ren")
                            | ("信", "xin")
                            | ("猜", "cai")
                            | ("试", "shi")
                            | ("练", "lian")
                            | ("玩", "wan")
                            | ("聊", "liao")
                            | ("谈", "tan")
                            | ("说", "shuo")
                            | ("讲", "jiang")
                            | ("听", "ting")
                            | ("闻", "wen")
                            | ("尝", "chang")
                            | ("摸", "mo")
                            | ("碰", "peng")
                            | ("抓", "zhua")
                            | ("握", "wo")
                            | ("抱", "bao")
                            | ("背", "bei")
                            | ("扛", "kang")
                            | ("抬", "tai")
                            | ("踩", "cai")
                            | ("踢", "ti")
                            | ("扔", "reng")
                            | ("丢", "diu")
                            | ("捡", "jian")
                            | ("藏", "cang")
                            | ("露", "lu")
                            | ("晒", "shai")
                            | ("晾", "liang")
                            | ("冻", "dong")
                            | ("烫", "tang")
                            | ("冲", "chong")
                            | ("淋", "lin")
                            | ("浇", "jiao")
                            | ("洒", "sa")
                            | ("滴", "di")
                            | ("见", "jian")
                            | ("成", "cheng")
                            | ("当", "dang")
                            | ("叫", "jiao")
                            | ("称", "cheng")
                            | ("变", "bian")
                            | ("化", "hua")
                            | ("描", "miao")
                            | ("续", "xu")
                            | ("干", "gan")
                            | ("待", "dai")
                    ) {
                        flags |= EntryMeta::CORE_VERB;
                    }
                    if matches!(
                        (text, pinyin),
                        ("扁", "bian")
                            | ("透", "tou")
                            | ("通", "tong")
                            | ("清", "qing")
                            | ("懂", "dong")
                            | ("破", "po")
                            | ("碎", "sui")
                            | ("烂", "lan")
                            | ("坏", "huai")
                            | ("净", "jing")
                            | ("干", "gan")
                            | ("湿", "shi")
                            | ("饱", "bao")
                            | ("熟", "shu")
                            | ("软", "ruan")
                            | ("硬", "ying")
                            | ("紧", "jin")
                            | ("松", "song")
                            | ("满", "man")
                            | ("空", "kong")
                            | ("平", "ping")
                            | ("直", "zhi")
                            | ("亮", "liang")
                            | ("冷", "leng")
                            | ("热", "re")
                            | ("凉", "liang")
                            | ("暖", "nuan")
                            | ("晚", "wan")
                            | ("早", "zao")
                            | ("快", "kuai")
                            | ("慢", "man")
                            | ("稳", "wen")
                            | ("准", "zhun")
                            | ("远", "yuan")
                            | ("近", "jin")
                            | ("深", "shen")
                            | ("浅", "qian")
                            | ("轻", "qing")
                            | ("重", "zhong")
                            | ("动", "dong")
                            | ("及", "ji")
                            | ("完", "wan")
                    ) {
                        flags |= EntryMeta::RESULT_COMP;
                    }
                    let affix_key = (u64::from(first) << 9) | u64::from(first_syl);
                    if let Some(&count) = suffix_counts.get(&affix_key) {
                        if count >= 20 {
                            suffix_score =
                                ((count as f32).ln() * 35.0).round().clamp(1.0, 255.0) as u8;
                        }
                    }
                    if let Some(&count) = prefix_counts.get(&affix_key) {
                        if count >= 32 {
                            prefix_score =
                                ((count as f32).ln() * 35.0).round().clamp(1.0, 255.0) as u8;
                        }
                    }
                }
                EntryMeta {
                    first,
                    last,
                    first_syl,
                    last_syl,
                    flags,
                    suffix_score,
                    prefix_score,
                }
            })
            .collect();
        self.max_letters = (0..self.entries.len() as u32)
            .map(|id| {
                self.entry(id)
                    .pinyin
                    .bytes()
                    .filter(|&b| b != b'\'')
                    .count()
            })
            .max()
            .unwrap_or(0);
        let syllables: BTreeSet<_> = include_str!("../../../data/syllables.txt")
            .split_ascii_whitespace()
            .collect();
        fn collect(
            d: &Dictionary,
            node: u32,
            key: &mut String,
            syllables: &BTreeSet<&str>,
            out: &mut Vec<u32>,
        ) {
            let n = d.nodes[node as usize];
            if key.len() > 1
                && syllables.contains(key.as_str())
                && (n.term_len > 0 || d.child(node, b'\'').is_some())
            {
                out.push(node);
            }
            if key.len() == 6 {
                return;
            }
            for e in d.edges_for(n) {
                if e.label == b'\'' {
                    continue;
                }
                key.push(e.label as char);
                collect(d, e.target, key, syllables, out);
                key.pop();
            }
        }
        let mut boundaries = vec![0];
        boundaries.extend(
            self.edges
                .iter()
                .filter(|e| e.label == b'\'')
                .map(|e| e.target),
        );
        let mut ends = Vec::new();
        let mut key = String::with_capacity(6);
        for boundary in boundaries {
            let children: Vec<_> = self.edges_for(self.nodes[boundary as usize]).to_vec();
            for edge in children {
                if edge.label == b'\'' {
                    continue;
                }
                ends.clear();
                key.clear();
                key.push(edge.label as char);
                collect(self, edge.target, &mut key, &syllables, &mut ends);
                ends.sort_unstable_by_key(|&n| self.nodes[n as usize].best);
                let node = &mut self.nodes[edge.target as usize];
                node.shortcut_start = self.shortcuts.len() as u32;
                node.shortcut_len = ends.len() as u16;
                self.shortcuts.extend_from_slice(&ends);
                // Also accept the ordinary zh/ch/sh consonant initials.
                if matches!(edge.label, b'z' | b'c' | b's') {
                    if let Some(digraph) = self.child(edge.target, b'h') {
                        ends.clear();
                        key.clear();
                        key.push(edge.label as char);
                        key.push('h');
                        collect(self, digraph, &mut key, &syllables, &mut ends);
                        ends.sort_unstable_by_key(|&n| self.nodes[n as usize].best);
                        let node = &mut self.nodes[digraph as usize];
                        node.shortcut_start = self.shortcuts.len() as u32;
                        node.shortcut_len = ends.len() as u16;
                        self.shortcuts.extend_from_slice(&ends);
                    }
                }
            }
        }
        self.shortcuts.shrink_to_fit();
    }
    fn advance_fast_with_seen(
        &self,
        active: &[u32],
        label: u8,
        next: &mut [u32; MAX_ACTIVE_STATES],
        capacity: usize,
        scratch: &mut FastScratch,
    ) -> (usize, bool) {
        let gen = scratch.next_gen();
        let seen_key = &mut scratch.seen_key;
        let seen_gen = &mut scratch.seen_gen;
        let mut len = 0;
        let mut limited = false;
        let mut worst_rank = u32::MAX;
        let mut worst_node = u32::MAX;
        let mut insert = |node: u32, rank: u32| -> bool {
            // Once `next` is full, any state strictly worse than the tail can
            // never enter `next`. Either it is new (overflow -> limited = true)
            // or it was already evicted (limited is already true).
            if len == capacity && (rank, node) >= (worst_rank, worst_node) {
                if (rank, node) > (worst_rank, worst_node) {
                    limited = true;
                }
                return rank <= worst_rank;
            }
            let mut slot = (node.wrapping_mul(2654435761) as usize) & 1023;
            let mut probes = 0;
            while seen_gen[slot] == gen {
                if seen_key[slot] == node {
                    return true;
                }
                slot = (slot + 1) & 1023;
                probes += 1;
                if probes == 1024 {
                    limited = true;
                    return true;
                }
            }
            seen_gen[slot] = gen;
            seen_key[slot] = node;
            let at = next[..len].partition_point(|&n| {
                (self.nodes[(n & !ABBREVIATED) as usize].best, n) <= (rank, node)
            });
            if len == capacity {
                limited = true;
            }
            if at < capacity {
                next.copy_within(at..len.min(capacity - 1), at + 1);
                next[at] = node;
                len = (len + 1).min(capacity);
                if len == capacity {
                    worst_node = next[capacity - 1];
                    worst_rank = self.nodes[(worst_node & !ABBREVIATED) as usize].best;
                }
            }
            true
        };
        for &state in active {
            let node = state & !ABBREVIATED;
            let direct = if state & ABBREVIATED != 0 && label != b'\'' {
                None
            } else {
                self.child(node, label)
            };
            let skipped = if label != b'\'' {
                self.child(node, b'\'').and_then(|n| self.child(n, label))
            } else {
                None
            };
            for child in direct.into_iter().chain(skipped) {
                let n = self.nodes[child as usize];
                let _ = insert(child, n.best);
                // `self.shortcuts` is sorted ascending by `nodes[end].best`, so
                // once `next` is full and `end.best > worst_rank`, no remaining
                // shortcut in this slice can enter `next`.
                for &end in &self.shortcuts
                    [n.shortcut_start as usize..n.shortcut_start as usize + n.shortcut_len as usize]
                {
                    let end_rank = self.nodes[end as usize].best;
                    if !insert(end | ABBREVIATED, end_rank) {
                        break;
                    }
                }
            }
        }
        (len, limited)
    }
    pub(crate) fn matches_fast(
        &self,
        input: &str,
        start: usize,
        limit: usize,
        emit: impl FnMut(u32, usize),
    ) -> bool {
        let mut scratch = FastScratch::new();
        self.matches_fast_reachable(input, start, limit, u64::MAX, &mut scratch, emit)
    }
    pub(crate) fn matches_fast_reachable(
        &self,
        input: &str,
        start: usize,
        limit: usize,
        reachable_ends: u64,
        scratch: &mut FastScratch,
        mut emit: impl FnMut(u32, usize),
    ) -> bool {
        if reachable_ends == 0 {
            return false;
        }
        let max_end = (63 - reachable_ends.leading_zeros() as usize).min(input.len());
        if start >= max_end {
            return false;
        }
        let mut active = [0; MAX_ACTIVE_STATES];
        let mut next = [0; MAX_ACTIVE_STATES];
        let mut len = 1;
        let mut limited = false;
        let mut letters = 0usize;
        for (offset, label) in input.as_bytes()[start..max_end].iter().copied().enumerate() {
            if label != b'\'' {
                letters += 1;
                if letters > self.max_letters {
                    break;
                }
            }
            let (n, l) = self.advance_fast_with_seen(&active[..len], label, &mut next, 96, scratch);
            len = n;
            limited |= l;
            std::mem::swap(&mut active, &mut next);
            if len == 0 {
                break;
            }
            let mut end = start + offset + 1;
            if input.as_bytes().get(end) == Some(&b'\'') {
                end += 1;
            }
            if end > max_end || (reachable_ends & (1u64 << end)) == 0 {
                continue;
            }
            for (i, &state) in active[..len].iter().enumerate() {
                let node = state & !ABBREVIATED;
                if active[..i].iter().any(|&old| old & !ABBREVIATED == node) {
                    continue;
                }
                let n = self.nodes[node as usize];
                for &id in &self.terminals[n.term_start as usize
                    ..n.term_start as usize + (n.term_len as usize).min(limit)]
                {
                    emit(id, end);
                }
            }
        }
        limited
    }
    pub(crate) fn continuations(&self, prefix: &str, mut emit: impl FnMut(u32, u8)) -> bool {
        let at = self
            .text_index
            .partition_point(|&id| self.entry(id).text < prefix);
        for (visited, &id) in self.text_index[at..].iter().enumerate() {
            let text = self.entry(id).text;
            if !text.starts_with(prefix) {
                break;
            }
            if visited == 4096 {
                return true;
            }
            if text.len() > prefix.len() {
                emit(id, prefix.len() as u8);
            }
        }
        false
    }
    pub(crate) fn context_bonus(&self, context: &str, next: &str) -> f32 {
        let mut bonus = crate::language::bonus(context, next);
        let mut bytes = [0u8; MAX_TEXT_BYTES];
        for (start, _) in context.char_indices().rev().take(4) {
            let suffix = &context[start..];
            let size = suffix.len() + next.len();
            if size > MAX_TEXT_BYTES {
                continue;
            }
            bytes[..suffix.len()].copy_from_slice(suffix.as_bytes());
            bytes[suffix.len()..size].copy_from_slice(next.as_bytes());
            let pair = std::str::from_utf8(&bytes[..size]).expect("UTF-8 words");
            let at = self
                .text_index
                .partition_point(|&id| self.entry(id).text < pair);
            if let Some(&id) = self.text_index.get(at) {
                let e = self.entry(id);
                if e.text == pair {
                    bonus = bonus.max(2.0 + (e.frequency as f32).ln() * 0.3);
                }
            }
        }
        bonus
    }
    pub fn entry_count(&self) -> usize {
        self.entries.len()
    }
    /// Number of words whose strict one-letter keys had to be truncated by
    /// [`MAX_INITIAL_KEYS`]. Non-zero means the one-letter lane is incomplete for
    /// those words, so the loss is reportable instead of silent (review R12).
    pub fn initials_truncated_words(&self) -> usize {
        self.initials_limited
    }
    pub fn estimated_heap_bytes(&self) -> usize {
        self.entries.capacity() * std::mem::size_of::<Entry>()
            + self.nodes.capacity() * std::mem::size_of::<Node>()
            + self.edges.capacity() * std::mem::size_of::<Edge>()
            + self.terminals.capacity() * 4
            + self.pool.capacity()
            + self.shortcuts.capacity() * 4
            + self.text_index.capacity() * 4
            + self.initials_keys.capacity()
            + self.initials_groups.capacity() * std::mem::size_of::<InitialGroup>()
            + self.initials_words.capacity() * 4
            + self.boundary_words.heap_bytes()
            + self.adjacency.heap_bytes()
            + self.reading_adjacency.heap_bytes()
            + self.meta.capacity() * std::mem::size_of::<EntryMeta>()
    }
    pub(crate) fn entry(&self, id: u32) -> Candidate<'_> {
        let e = self.entries[id as usize];
        Candidate {
            pinyin: &self.pool[e.pinyin as usize..e.pinyin as usize + e.pinyin_len as usize],
            text: &self.pool[e.text as usize..e.text as usize + e.text_len as usize],
            frequency: e.frequency,
        }
    }
    pub(crate) fn entry_meta(&self, id: u32) -> EntryMeta {
        self.meta[id as usize]
    }
    pub(crate) fn max_single_letters(&self) -> usize {
        self.max_single_letters
    }
    pub(crate) fn single_has_separator(&self) -> bool {
        self.single_has_sep
    }
    /// Sound one-sided reading-aware adjacency test: `false` proves no reading-
    /// consistent boundary witness can cross `(a_meta, b_meta)`. Falls back to
    /// text-only adjacency when either side has a non-canonical spelling.
    pub(crate) fn reading_adjacency_may_contain(&self, a: EntryMeta, b: EntryMeta) -> bool {
        if a.last_syl == u16::MAX || b.first_syl == u16::MAX {
            self.adjacency.may_contain(a.last, b.first)
        } else {
            self.reading_adjacency
                .may_contain(a.last, b.first, a.last_syl, b.first_syl)
        }
    }
    /// Exact check whether `(a.last, b.first)` occurs adjacent with the same
    /// syllable readings inside any 2..=6 char dictionary word (even as an
    /// interior bigram such as `装+袋` inside `包装袋`).
    pub(crate) fn reading_adjacency_contains(&self, a: EntryMeta, b: EntryMeta) -> bool {
        a.last_syl != u16::MAX
            && b.first_syl != u16::MAX
            && self
                .reading_adjacency
                .contains(a.last, b.first, a.last_syl, b.first_syl)
    }
    /// Whether `input` parses completely into canonical syllables that each have
    /// at least one single-character reading in this dictionary (stack DP, zero
    /// allocations). Used to gate mixed fallback on real dictionaries without
    /// firing on sparse word-only test lexicons.
    pub(crate) fn all_syllables_have_single_chars(&self, input: &str) -> bool {
        if input.is_empty() || input.len() > MAX_INPUT_BYTES {
            return false;
        }
        let mut reachable = [false; MAX_INPUT_BYTES + 1];
        reachable[0] = true;
        let bytes = input.as_bytes();
        for at in 0..bytes.len() {
            if !reachable[at] {
                continue;
            }
            if bytes[at] == b'\'' {
                reachable[at + 1] = true;
                continue;
            }
            for end in at + 1..=(at + 6).min(bytes.len()) {
                let Some(sid) = crate::syllables::index(&input[at..end]) else {
                    continue;
                };
                if self.single_char_syllables[(sid >> 6) as usize] & (1u64 << (sid & 63)) == 0 {
                    continue;
                }
                let next = end + usize::from(bytes.get(end) == Some(&b'\''));
                if next <= bytes.len() {
                    reachable[next] = true;
                }
            }
        }
        reachable[bytes.len()]
    }
    /// Evidence for learning promotion must attest both text and pronunciation.
    pub(crate) fn attests(&self, text: &str, input: &str, flags: u32) -> bool {
        if let Some((start, end, _)) = self.initials_range(input) {
            if self.initials_words[start as usize..end as usize]
                .iter()
                .any(|&id| self.entry(id).text == text)
            {
                return true;
            }
        }
        let start = self
            .text_index
            .partition_point(|&id| self.entry(id).text < text);
        self.text_index[start..]
            .iter()
            .take_while(|&&id| self.entry(id).text == text)
            .any(|&id| {
                crate::fuzzy::complete_annotations(input, self.entry(id).pinyin, flags).is_some()
            })
    }
    /// Whether `text` reads character by character along `key`: each character is
    /// attested as a single character on its own syllable span. A phrase built by
    /// selecting segments in a row (全家+桶 on `quanjiatong`) always has this shape;
    /// a word that only a since-detached lexicon spelled does not.
    pub(crate) fn composes_by_characters(&self, text: &str, key: &str) -> bool {
        if key.len() >= 64 {
            return false;
        }
        let mut reachable = 1u64;
        let mut buffer = [0u8; 4];
        for c in text.chars() {
            let character = c.encode_utf8(&mut buffer);
            let mut next = 0u64;
            for start in 0..key.len() {
                if reachable & (1 << start) == 0 {
                    continue;
                }
                let start = if key.as_bytes()[start] == b'\'' {
                    start + 1
                } else {
                    start
                };
                for end in start + 1..=(start + 6).min(key.len()) {
                    let syllable = &key[start..end];
                    if crate::syllables::contains(syllable) && self.attests(character, syllable, 0)
                    {
                        next |= 1 << end;
                    }
                }
            }
            if next == 0 {
                return false;
            }
            reachable = next;
        }
        reachable & (1 << key.len()) != 0
    }
    /// A lexical witness must cross the boundary, not merely occur on one side.
    pub(crate) fn attests_boundary(&self, left: &str, right: &str) -> bool {
        // Every probe below joins a suffix of `left` to a prefix of `right`, so the
        // pair straddling that join is always `(last scalar of left, first scalar
        // of right)`. If that pair occurs inside no boundary word, no probe can
        // succeed — a single resident bit answers the call instead of walking up
        // to nine encodings that each miss the multi-megabyte exact set.
        let (Some(l), Some(r)) = (left.chars().next_back(), right.chars().next()) else {
            return false;
        };
        if !self.adjacency.may_contain(u32::from(l), u32::from(r)) {
            return false;
        }
        for (start, _) in left.char_indices().rev().take(3) {
            let mut code = left[start..]
                .chars()
                .fold(0u128, |v, c| (v << 21) | u128::from(u32::from(c) + 1));
            for c in right.chars().take(3) {
                code = (code << 21) | u128::from(u32::from(c) + 1);
                if self.boundary_words.contains(code) {
                    return true;
                }
            }
        }
        false
    }
    /// Polyphone-verified boundary witness: requires the straddling character
    /// pair to share both text AND pronunciation in some 2..=6 char dictionary
    /// entry, preventing `大(dai)` from inheriting `大(da)` witnesses.
    pub(crate) fn attests_boundary_reading(
        &self,
        a: &str,
        b: &str,
        a_meta: EntryMeta,
        b_meta: EntryMeta,
    ) -> bool {
        if a_meta.last_syl != u16::MAX
            && b_meta.first_syl != u16::MAX
            && !self.reading_adjacency.contains(
                a_meta.last,
                b_meta.first,
                a_meta.last_syl,
                b_meta.first_syl,
            )
        {
            return false;
        }
        self.attests_boundary(a, b)
    }
    /// The same suffix/prefix split walk as [`Self::attests_boundary`], without the
    /// adjacency prefilter. Test-only: it is the oracle the gate has to agree with
    /// on every "not attested" answer, and it is the implementation the gate was
    /// carved out of, so the two must stay in step (I16).
    #[cfg(test)]
    pub(crate) fn boundary_probe_unfiltered(&self, left: &str, right: &str) -> bool {
        for (start, _) in left.char_indices().rev().take(3) {
            let mut code = left[start..]
                .chars()
                .fold(0u128, |v, c| (v << 21) | u128::from(u32::from(c) + 1));
            for c in right.chars().take(3) {
                code = (code << 21) | u128::from(u32::from(c) + 1);
                if self.boundary_words.contains(code) {
                    return true;
                }
            }
        }
        false
    }
    pub(crate) fn word_cost(&self, id: u32) -> f32 {
        self.entries[id as usize].cost
    }
    pub(crate) fn corrected_pronunciation(
        &self,
        text: &str,
        input: &str,
        flags: u32,
    ) -> Option<&str> {
        if let Some((start, end, _)) = self.initials_range(input) {
            if let Some(&id) = self.initials_words[start as usize..end as usize]
                .iter()
                .find(|&&id| self.entry(id).text == text)
            {
                return Some(self.entry(id).pinyin);
            }
        }
        if flags == 0 {
            return None;
        }
        let start = self
            .text_index
            .partition_point(|&id| self.entry(id).text < text);
        self.text_index[start..]
            .iter()
            .take_while(|&&id| self.entry(id).text == text)
            .take(64)
            .map(|&id| self.entry(id).pinyin)
            .find(|&pinyin| {
                crate::fuzzy::annotations(input, pinyin, flags).is_some_and(|marks| marks != [0; 4])
            })
    }
    fn edges_for(&self, node: Node) -> &[Edge] {
        &self.edges[node.edge_start as usize..node.edge_start as usize + node.edge_len as usize]
    }
    fn child(&self, node: u32, label: u8) -> Option<u32> {
        let edges = self.edges_for(self.nodes[node as usize]);
        edges
            .binary_search_by_key(&label, |e| e.label)
            .ok()
            .map(|i| edges[i].target)
    }
    /// Bounded trie alignment, never a dictionary-wide edit-distance scan.
    /// One keyboard error per syllable, two per word; phonetic rules are anchored.
    pub(crate) fn tolerant_bounded(
        &self,
        input: &str,
        query: TolerantQuery,
        scratch: &mut TolerantScratch,
        mut emit: impl FnMut(u32, usize, u8),
    ) -> bool {
        use crate::fuzzy::*;
        let TolerantQuery {
            start,
            flags,
            max_cost,
            reachable_ends,
        } = query;
        let raw = input.as_bytes();
        if flags == 0 || start >= raw.len() || reachable_ends == 0 {
            return false;
        }
        let max_end = (63 - reachable_ends.leading_zeros() as usize).min(raw.len());
        if start >= max_end {
            return false;
        }
        let allow_typo = raw[start..].iter().filter(|&&c| c != b'\'').count() >= 3;
        let gen = scratch.next_gen();
        let queue = &mut scratch.queue;
        let seen_key = &mut scratch.seen_key;
        let seen_gen = &mut scratch.seen_gen;
        queue[0] = TolerantState {
            node: 0,
            pos: start as u8,
            depth: 0,
            typo: 0,
            total: 0,
            cost: 0,
        };
        let (mut head, mut tail, mut limited) = (0, 1, false);
        while head < tail {
            let s = queue[head];
            head += 1;
            let pos = s.pos as usize;
            let node = self.nodes[s.node as usize];
            if pos > start {
                let end = pos + usize::from(raw.get(pos) == Some(&b'\''));
                if (end <= 63 && (reachable_ends & (1u64 << end)) != 0)
                    || (pos <= 63 && (reachable_ends & (1u64 << pos)) != 0)
                {
                    emit(s.node, pos, s.cost);
                }
            }
            let mut put = |value: TolerantState| {
                if value.cost > max_cost || value.pos as usize > max_end {
                    return;
                }
                if tail == queue.len() {
                    limited = true;
                    return;
                }
                let key = u64::from(value.node)
                    | (u64::from(value.pos) << 32)
                    | (u64::from(value.depth) << 40)
                    | (u64::from(value.typo) << 48)
                    | (u64::from(value.total) << 49)
                    | (u64::from(value.cost) << 51);
                let mut at = (key.wrapping_mul(11400714819323198485) >> 51) as usize;
                while seen_gen[at] == gen && seen_key[at] != key {
                    at = (at + 1) & 8191;
                }
                if seen_gen[at] == gen {
                    return;
                }
                seen_gen[at] = gen;
                seen_key[at] = key;
                queue[tail] = value;
                tail += 1;
            };
            // A missing final letter may be immediately before a separator or
            // the end of input. Do not require another typed letter to recall it.
            let typing = allow_typo && s.typo == 0 && s.total < 2 && s.cost + 2 <= max_cost;
            if typing && flags & OMIT != 0 && s.depth < 6 {
                for edge in self.edges_for(node) {
                    if edge.label.is_ascii_lowercase() {
                        put(TolerantState {
                            node: edge.target,
                            depth: s.depth + 1,
                            typo: 1,
                            total: s.total + 1,
                            cost: s.cost + 2,
                            ..s
                        });
                    }
                }
            }
            if pos >= max_end {
                continue;
            }
            if let Some(next) = self.child(s.node, b'\'') {
                if s.depth > 0 {
                    put(TolerantState {
                        node: next,
                        pos: s.pos + u8::from(raw[pos] == b'\''),
                        depth: 0,
                        typo: 0,
                        ..s
                    });
                }
            }
            if raw[pos] == b'\'' {
                continue;
            }
            if let Some(next) = self.child(s.node, raw[pos]) {
                put(TolerantState {
                    node: next,
                    pos: s.pos + 1,
                    depth: s.depth + 1,
                    ..s
                });
            }
            // Never interpret a one/two-letter initial as a keyboard mistake.
            if typing {
                if flags & SWAP != 0 && pos + 1 < max_end && raw[pos] != raw[pos + 1] {
                    // A transposition routinely straddles a syllable boundary
                    // (`guan'ai` typed as `guaani`), so either letter of the pair
                    // may step over the separator the exact path also crosses.
                    // Crossing restarts the within-syllable error budget.
                    let mut crossed = false;
                    let step =
                        |node: u32, label: u8, crossed: &mut bool| match self.child(node, label) {
                            Some(next) => Some(next),
                            None => self
                                .child(node, b'\'')
                                .and_then(|next| self.child(next, label))
                                .inspect(|_| *crossed = true),
                        };
                    let first = step(s.node, raw[pos + 1], &mut crossed);
                    if let Some(next) = first.and_then(|n| step(n, raw[pos], &mut crossed)) {
                        put(TolerantState {
                            node: next,
                            pos: s.pos + 2,
                            depth: if crossed { 1 } else { s.depth + 2 },
                            typo: 1,
                            total: s.total + 1,
                            cost: s.cost + 2,
                        });
                    }
                }
                if flags & NEIGHBOR != 0 && s.depth < 6 {
                    for edge in self.edges_for(node) {
                        if edge.label.is_ascii_lowercase() && neighbors(raw[pos], edge.label) {
                            put(TolerantState {
                                node: edge.target,
                                pos: s.pos + 1,
                                depth: s.depth + 1,
                                typo: 1,
                                total: s.total + 1,
                                cost: s.cost + 2,
                            });
                        }
                    }
                }
                if flags & REPEAT != 0 && s.depth > 0 && pos > start && raw[pos] == raw[pos - 1] {
                    put(TolerantState {
                        pos: s.pos + 1,
                        typo: 1,
                        total: s.total + 1,
                        cost: s.cost + 2,
                        ..s
                    });
                }
            }
            if s.cost >= max_cost || s.cost >= 12 {
                continue;
            }
            for (rule, (left, right, initial)) in RULES.iter().enumerate() {
                if flags & (1 << rule) == 0 || (*initial && s.depth != 0) {
                    continue;
                }
                for (canonical, typed) in [(*left, *right), (*right, *left)] {
                    if pos + typed.len() > max_end || !raw[pos..].starts_with(typed) {
                        continue;
                    }
                    let mut next = Some(s.node);
                    for &letter in canonical {
                        next = next.and_then(|n| self.child(n, letter));
                    }
                    if let Some(next) = next {
                        let end = self.nodes[next as usize];
                        if !initial && end.term_len == 0 && self.child(next, b'\'').is_none() {
                            continue;
                        }
                        put(TolerantState {
                            node: next,
                            pos: (pos + typed.len()) as u8,
                            depth: s.depth + canonical.len() as u8,
                            cost: s.cost + 1,
                            ..s
                        });
                    }
                }
            }
        }
        limited
    }
    pub(crate) fn matches_tolerant_bounded(
        &self,
        input: &str,
        query: TolerantQuery,
        limit: usize,
        scratch: &mut TolerantScratch,
        mut emit: impl FnMut(u32, usize, u8),
    ) -> bool {
        let reachable_ends = query.reachable_ends;
        self.tolerant_bounded(input, query, scratch, |node, end, cost| {
            if cost == 0 {
                return;
            }
            let n = self.nodes[node as usize];
            if n.term_len == 0 {
                return;
            }
            let end = end + usize::from(input.as_bytes().get(end) == Some(&b'\''));
            if end > 63 || (reachable_ends & (1u64 << end)) == 0 {
                return;
            }
            for &id in &self.terminals
                [n.term_start as usize..n.term_start as usize + (n.term_len as usize).min(limit)]
            {
                emit(id, end, cost);
            }
        })
    }
    fn advance(
        &self,
        active: &[u32],
        label: u8,
        next: &mut [u32; MAX_ACTIVE_STATES],
    ) -> Result<usize, LookupError> {
        let mut len = 0;
        for &node in active {
            let direct = self.child(node, label);
            let skipped = if label != b'\'' {
                self.child(node, b'\'').and_then(|n| self.child(n, label))
            } else {
                None
            };
            for child in direct.into_iter().chain(skipped) {
                if len == MAX_ACTIVE_STATES {
                    return Err(LookupError::TooAmbiguous);
                }
                next[len] = child;
                len += 1;
            }
        }
        Ok(len)
    }
    /// Lightweight ambiguity check equivalent to `CandidateCursor::reset` without
    /// initializing a 10 KiB frontier heap or walking completions.
    pub(crate) fn validate_ambiguity(&self, input: &str) -> Result<(), LookupError> {
        if !valid_input(input) {
            return Err(LookupError::InvalidInput);
        }
        let mut active = [0; MAX_ACTIVE_STATES];
        let mut next = [0; MAX_ACTIVE_STATES];
        let mut len = usize::from(!input.is_empty());
        for (at, label) in input.bytes().map(|b| b.to_ascii_lowercase()).enumerate() {
            len = if label == b'\'' && at + 1 == input.len() {
                self.trailing_boundary(&active[..len], &mut next)
            } else {
                self.advance(&active[..len], label, &mut next)?
            };
            if len == 0 {
                break;
            }
            std::mem::swap(&mut active, &mut next);
        }
        Ok(())
    }
    fn trailing_boundary(&self, active: &[u32], next: &mut [u32; MAX_ACTIVE_STATES]) -> usize {
        let mut len = 0;
        for &state in active {
            let node = state & !ABBREVIATED;
            // A real next-syllable edge still means continuation (ni' -> ni'hao).
            // Only a completed terminal without that edge may absorb a trailing
            // separator. Never reinterpret an incomplete syllable as a word.
            if let Some(child) = self.child(node, b'\'') {
                next[len] = child;
            } else if self.nodes[node as usize].term_len != 0 {
                next[len] = state;
            } else {
                continue;
            }
            len += 1;
        }
        len
    }
    /// Exact whole-word full/initial mixtures, ranked by dictionary frequency.
    /// The boolean reports pruning; unlike lookup this does not complete tails.
    pub fn lookup_fast(&self, input: &str) -> Result<(Candidates, bool), LookupError> {
        if !valid_input(input) {
            return Err(LookupError::InvalidInput);
        }
        let mut cursor = CandidateCursor::new();
        let limited = cursor.reset_fast(self, input)?;
        let mut results = Candidates::default();
        while results.len < MAX_CANDIDATES {
            let Some(id) = cursor.next(self)? else {
                break;
            };
            if results.ids[..results.len]
                .iter()
                .any(|&old| self.entry(old).text == self.entry(id).text)
            {
                continue;
            }
            results.ids[results.len] = id;
            results.len += 1;
        }
        Ok((results, limited))
    }
    pub fn lookup(&self, input: &str) -> Result<Candidates, LookupError> {
        let mut cursor = CandidateCursor::new();
        cursor.reset(self, input)?;
        let mut results = Candidates::default();
        while results.len < MAX_CANDIDATES {
            let Some(id) = cursor.next(self)? else {
                break;
            };
            if results.ids[..results.len]
                .iter()
                .any(|&old| self.entry(old).text == self.entry(id).text)
            {
                continue;
            }
            results.ids[results.len] = id;
            results.len += 1;
        }
        Ok(results)
    }
    /// Emit lexical edges of the pronunciation DAG. Separators at word boundaries
    /// belong to the preceding edge. Each terminal supplies its best `limit` words.
    pub(crate) fn matches(
        &self,
        input: &str,
        start: usize,
        limit: usize,
        emit: impl FnMut(u32, usize),
    ) -> Result<(), LookupError> {
        self.matches_reachable(input, start, limit, u64::MAX, emit)
    }
    pub(crate) fn matches_reachable(
        &self,
        input: &str,
        start: usize,
        limit: usize,
        reachable_ends: u64,
        mut emit: impl FnMut(u32, usize),
    ) -> Result<(), LookupError> {
        if reachable_ends == 0 {
            return Ok(());
        }
        let max_end = (63 - reachable_ends.leading_zeros() as usize).min(input.len());
        if start >= max_end {
            return Ok(());
        }
        let mut active = [0; MAX_ACTIVE_STATES];
        let mut next = [0; MAX_ACTIVE_STATES];
        let mut len = 1;
        for (offset, label) in input.as_bytes()[start..max_end].iter().copied().enumerate() {
            len = self.advance(&active[..len], label, &mut next)?;
            std::mem::swap(&mut active, &mut next);
            if len == 0 {
                break;
            }
            let mut end = start + offset + 1;
            if input.as_bytes().get(end) == Some(&b'\'') {
                end += 1;
            }
            if end > max_end || (reachable_ends & (1u64 << end)) == 0 {
                continue;
            }
            for &node in &active[..len] {
                let node = self.nodes[node as usize];
                for &id in &self.terminals[node.term_start as usize
                    ..node.term_start as usize + (node.term_len as usize).min(limit)]
                {
                    emit(id, end);
                }
            }
        }
        Ok(())
    }

    /// Fixed-width LE arrays and a single UTF-8 pool; deterministic across targets.
    pub fn to_binary(&self) -> Vec<u8> {
        let mut output = Vec::new();
        output.extend_from_slice(b"MSWYDICT");
        for value in [
            2,
            self.entries.len() as u32,
            self.nodes.len() as u32,
            self.edges.len() as u32,
            self.terminals.len() as u32,
            self.pool.len() as u32,
            0,
        ] {
            output.extend_from_slice(&value.to_le_bytes());
        }
        for e in &self.entries {
            for v in [e.pinyin, e.text, e.frequency] {
                output.extend_from_slice(&v.to_le_bytes());
            }
            output.extend_from_slice(&e.pinyin_len.to_le_bytes());
            output.extend_from_slice(&e.text_len.to_le_bytes());
        }
        for n in &self.nodes {
            for v in [n.edge_start, n.term_start, n.best] {
                output.extend_from_slice(&v.to_le_bytes());
            }
            output.extend_from_slice(&n.edge_len.to_le_bytes());
            output.extend_from_slice(&n.term_len.to_le_bytes());
        }
        for e in &self.edges {
            output.extend_from_slice(&u32::from(e.label).to_le_bytes());
            output.extend_from_slice(&e.target.to_le_bytes());
        }
        for t in &self.terminals {
            output.extend_from_slice(&t.to_le_bytes());
        }
        output.extend_from_slice(self.pool.as_bytes());
        let checksum = crc32(&output[36..]);
        output[32..36].copy_from_slice(&checksum.to_le_bytes());
        output
    }
    pub fn from_binary(bytes: &[u8]) -> Result<Self, DictionaryError> {
        if bytes.len() < 36 || bytes.len() > MAX_DICTIONARY_BYTES || &bytes[..8] != b"MSWYDICT" {
            return Err(error("invalid binary header/size"));
        }
        let word = |at: usize| u32::from_le_bytes(bytes[at..at + 4].try_into().unwrap()) as usize;
        if !matches!(word(8), 1 | 2) || word(32) as u32 != crc32(&bytes[36..]) {
            return Err(error("unsupported version or checksum mismatch"));
        }
        let (ec, nc, xc, tc, pc) = (word(12), word(16), word(20), word(24), word(28));
        // u32 sizes promoted to u64 prevent overflow on 32-bit consumers.
        let expected =
            36 + ec as u64 * 16 + nc as u64 * 16 + xc as u64 * 8 + tc as u64 * 4 + pc as u64;
        if ec == 0
            || ec > MAX_ENTRIES
            || nc == 0
            || xc != nc - 1
            || tc != ec + nc
            || expected != bytes.len() as u64
        {
            return Err(error("invalid binary section lengths"));
        }
        let mut d = Self {
            entries: Vec::with_capacity(ec),
            nodes: Vec::with_capacity(nc),
            edges: Vec::with_capacity(xc),
            terminals: Vec::with_capacity(tc),
            pool: String::new(),
            total_frequency: 0.0,
            shortcuts: Vec::new(),
            text_index: Vec::new(),
            boundary_words: BoundaryIndex::default(),
            adjacency: AdjacencyFilter::default(),
            reading_adjacency: ReadingAdjacency::default(),
            single_char_syllables: [0; 8],
            meta: Vec::new(),
            max_letters: 0,
            max_single_letters: 0,
            single_has_sep: false,
            initials_keys: String::new(),
            initials_groups: Vec::new(),
            initials_words: Vec::new(),
            initials_limited: 0,
        };
        let half = |at: usize| u16::from_le_bytes(bytes[at..at + 2].try_into().unwrap());
        let mut at = 36;
        for _ in 0..ec {
            d.entries.push(Entry {
                pinyin: word(at) as u32,
                text: word(at + 4) as u32,
                frequency: word(at + 8) as u32,
                cost: 0.0,
                pinyin_len: half(at + 12),
                text_len: half(at + 14),
            });
            at += 16;
        }
        for _ in 0..nc {
            d.nodes.push(Node {
                edge_start: word(at) as u32,
                term_start: word(at + 4) as u32,
                best: word(at + 8) as u32,
                edge_len: half(at + 12),
                term_len: half(at + 14),
                shortcut_start: 0,
                shortcut_len: 0,
            });
            at += 16;
        }
        for _ in 0..xc {
            let label = word(at);
            if label > 255 {
                return Err(error("invalid edge label"));
            }
            d.edges.push(Edge {
                label: label as u8,
                target: word(at + 4) as u32,
            });
            at += 8;
        }
        for _ in 0..tc {
            d.terminals.push(word(at) as u32);
            at += 4;
        }
        d.pool = std::str::from_utf8(&bytes[at..])
            .map_err(|_| error("invalid UTF-8 pool"))?
            .to_owned();
        let mut offset = 0;
        for (id, e) in d.entries.iter().enumerate() {
            let text_end = (e.text as usize)
                .checked_add(e.text_len as usize)
                .ok_or_else(|| error("string range overflow"))?;
            if e.pinyin as usize != offset
                || e.text as usize != offset + e.pinyin_len as usize
                || text_end > pc
                || !d.pool.is_char_boundary(offset)
                || !d.pool.is_char_boundary(e.text as usize)
                || !d.pool.is_char_boundary(text_end)
            {
                return Err(error("invalid string offsets"));
            }
            let c = d.entry(id as u32);
            if c.pinyin.is_empty()
                || !valid_pinyin(c.pinyin)
                || (word(8) == 1 && c.pinyin.len() > MAX_INPUT_BYTES)
                || c.pinyin.ends_with('\'')
                || c.pinyin.bytes().any(|b| b.is_ascii_uppercase())
                || c.text.is_empty()
                || c.text.len() > MAX_TEXT_BYTES
                || c.text.chars().any(char::is_control)
                || c.frequency == 0
            {
                return Err(error("invalid entry"));
            }
            if id > 0 {
                let p = d.entry(id as u32 - 1);
                if (std::cmp::Reverse(p.frequency), p.text, p.pinyin)
                    >= (std::cmp::Reverse(c.frequency), c.text, c.pinyin)
                {
                    return Err(error("invalid entry ordering"));
                }
            }
            d.total_frequency += f64::from(c.frequency);
            offset = text_end;
        }
        for entry in &mut d.entries {
            entry.cost = (d.total_frequency.ln() - f64::from(entry.frequency).ln() + 1.0) as f32;
        }
        if offset != pc {
            return Err(error("unreferenced pool bytes"));
        }
        let (mut edge_offset, mut term_offset) = (0, 0);
        let mut parents = vec![0u8; nc];
        let mut seen = vec![false; ec];
        for (index, &node) in d.nodes.iter().enumerate() {
            let edge_end = edge_offset + node.edge_len as usize;
            let term_end = term_offset + node.term_len as usize;
            if node.edge_start as usize != edge_offset
                || node.term_start as usize != term_offset
                || edge_end > xc
                || term_end >= tc
                || d.terminals[term_end] != NONE
                || node.best as usize >= ec
            {
                return Err(error("invalid node ranges"));
            }
            let mut last = 0;
            for edge in &d.edges[edge_offset..edge_end] {
                if edge.label <= last
                    || !(edge.label.is_ascii_lowercase() || edge.label == b'\'')
                    || edge.target as usize <= index
                    || edge.target as usize >= nc
                {
                    return Err(error("invalid trie edges"));
                }
                if parents[edge.target as usize] != 0 {
                    return Err(error("trie node has multiple parents"));
                }
                parents[edge.target as usize] = 1;
                last = edge.label;
            }
            let mut previous = None;
            for &id in &d.terminals[term_offset..term_end] {
                if id as usize >= ec || previous.is_some_and(|p| p >= id) || seen[id as usize] {
                    return Err(error("invalid terminal IDs"));
                }
                seen[id as usize] = true;
                previous = Some(id);
            }
            edge_offset = edge_end;
            term_offset = term_end + 1;
        }
        if edge_offset != xc
            || term_offset != tc
            || parents[1..].contains(&0)
            || seen.contains(&false)
        {
            return Err(error("incomplete trie"));
        }
        for &node in d.nodes.iter().rev() {
            let mut best = d.terminals[node.term_start as usize];
            for edge in d.edges_for(node) {
                best = best.min(d.nodes[edge.target as usize].best);
            }
            if best != node.best {
                return Err(error("invalid subtree ranking"));
            }
        }
        for id in 0..ec {
            let mut node = 0;
            for label in d.entry(id as u32).pinyin.bytes() {
                node = d
                    .child(node, label)
                    .ok_or_else(|| error("entry/trie mismatch"))?;
            }
            let n = d.nodes[node as usize];
            if d.terminals[n.term_start as usize..n.term_start as usize + n.term_len as usize]
                .binary_search(&(id as u32))
                .is_err()
            {
                return Err(error("entry/terminal mismatch"));
            }
        }
        d.build_shortcuts();
        Ok(d)
    }
}

#[derive(Clone, Copy, Default, PartialEq, Eq)]
struct TolerantState {
    node: u32,
    pos: u8,
    depth: u8,
    typo: u8,
    total: u8,
    cost: u8,
}
/// Bounded query parameters for [`Dictionary::tolerant_bounded`] and
/// [`Dictionary::matches_tolerant_bounded`].
#[derive(Clone, Copy)]
pub(crate) struct TolerantQuery {
    pub(crate) start: usize,
    pub(crate) flags: u32,
    pub(crate) max_cost: u8,
    pub(crate) reachable_ends: u64,
}
/// Reusable stack scratchpad for `Dictionary::tolerant_bounded`. Allocated once
/// per `Decoder::compute` (never inside `Session`) to avoid zeroing 112 KiB of
/// stack state on every start offset of a long input.
pub(crate) struct TolerantScratch {
    queue: [TolerantState; 4096],
    seen_key: [u64; 8192],
    seen_gen: [u8; 8192],
    gen: u8,
}
impl TolerantScratch {
    pub(crate) fn new() -> Self {
        Self {
            queue: [TolerantState::default(); 4096],
            seen_key: [0; 8192],
            seen_gen: [0; 8192],
            gen: 0,
        }
    }
    fn next_gen(&mut self) -> u8 {
        if self.gen == u8::MAX {
            self.seen_gen.fill(0);
            self.gen = 1;
        } else {
            self.gen += 1;
        }
        self.gen
    }
}
/// Reusable generation-stamped deduplication scratchpad for `advance_fast_with_seen`.
pub(crate) struct FastScratch {
    seen_key: [u32; 1024],
    seen_gen: [u8; 1024],
    gen: u8,
}
impl FastScratch {
    pub(crate) fn new() -> Self {
        Self {
            seen_key: [0; 1024],
            seen_gen: [0; 1024],
            gen: 0,
        }
    }
    fn next_gen(&mut self) -> u8 {
        if self.gen == u8::MAX {
            self.seen_gen.fill(0);
            self.gen = 1;
        } else {
            self.gen += 1;
        }
        self.gen
    }
}

#[derive(Debug, Clone, Copy, Default, PartialEq, Eq, PartialOrd, Ord)]
struct HeapItem {
    rank: u32,
    source: u32,
}
/// Resumable best-first traversal. Heap has an explicit work budget; exhaustion
/// is reported, never mistaken for the end of a homophone list.
#[derive(Clone)]
pub struct CandidateCursor {
    heap: [HeapItem; FRONTIER],
    len: usize,
    roots: [u32; MAX_ACTIVE_STATES],
    root_len: usize,
    completions: bool,
}
impl Default for CandidateCursor {
    fn default() -> Self {
        Self::new()
    }
}
impl CandidateCursor {
    pub fn new() -> Self {
        Self {
            heap: [HeapItem::default(); FRONTIER],
            len: 0,
            roots: [0; MAX_ACTIVE_STATES],
            root_len: 0,
            completions: false,
        }
    }
    fn push(&mut self, item: HeapItem) -> Result<(), LookupError> {
        if self.len == FRONTIER {
            return Err(LookupError::TooAmbiguous);
        }
        let mut at = self.len;
        self.len += 1;
        while at > 0 {
            let parent = (at - 1) / 2;
            if self.heap[parent] <= item {
                break;
            }
            self.heap[at] = self.heap[parent];
            at = parent;
        }
        self.heap[at] = item;
        Ok(())
    }
    fn pop(&mut self) -> Option<HeapItem> {
        if self.len == 0 {
            return None;
        }
        let result = self.heap[0];
        self.len -= 1;
        let item = self.heap[self.len];
        let mut at = 0;
        while at * 2 + 1 < self.len {
            let mut child = at * 2 + 1;
            if child + 1 < self.len && self.heap[child + 1] < self.heap[child] {
                child += 1;
            }
            if item <= self.heap[child] {
                break;
            }
            self.heap[at] = self.heap[child];
            at = child;
        }
        self.heap[at] = item;
        Some(result)
    }
    pub fn reset(&mut self, d: &Dictionary, input: &str) -> Result<(), LookupError> {
        if !valid_input(input) {
            return Err(LookupError::InvalidInput);
        }
        let mut active = [0; MAX_ACTIVE_STATES];
        let mut next = [0; MAX_ACTIVE_STATES];
        let mut len = usize::from(!input.is_empty());
        for (at, label) in input.bytes().map(|b| b.to_ascii_lowercase()).enumerate() {
            len = if label == b'\'' && at + 1 == input.len() {
                d.trailing_boundary(&active[..len], &mut next)
            } else {
                d.advance(&active[..len], label, &mut next)?
            };
            std::mem::swap(&mut active, &mut next);
            if len == 0 {
                break;
            }
        }
        self.len = 0;
        self.root_len = len;
        self.roots[..len].copy_from_slice(&active[..len]);
        self.completions = false;
        for &node in &active[..len] {
            let n = d.nodes[node as usize];
            if n.term_len > 0 {
                self.push(HeapItem {
                    rank: d.terminals[n.term_start as usize],
                    source: TERMINAL | n.term_start,
                })?;
            }
        }
        Ok(())
    }
    pub(crate) fn reset_fast(&mut self, d: &Dictionary, input: &str) -> Result<bool, LookupError> {
        self.len = 0;
        self.root_len = 0;
        self.completions = true;
        if input.bytes().filter(|&b| b != b'\'').count() > d.max_letters {
            return Ok(false);
        }
        let mut active = [0; MAX_ACTIVE_STATES];
        let mut next = [0; MAX_ACTIVE_STATES];
        let mut scratch = FastScratch::new();
        let mut len = usize::from(!input.is_empty());
        let mut limited = false;
        if !valid_input(input) {
            return Err(LookupError::InvalidInput);
        }
        for (at, label) in input.bytes().map(|b| b.to_ascii_lowercase()).enumerate() {
            let (n, l) = if label == b'\'' && at + 1 == input.len() {
                (d.trailing_boundary(&active[..len], &mut next), false)
            } else {
                d.advance_fast_with_seen(
                    &active[..len],
                    label,
                    &mut next,
                    MAX_ACTIVE_STATES,
                    &mut scratch,
                )
            };
            len = n;
            limited |= l;
            std::mem::swap(&mut active, &mut next);
            if len == 0 {
                break;
            }
        }
        self.len = 0;
        self.root_len = 0;
        self.completions = true;
        for (i, &state) in active[..len].iter().enumerate() {
            let node = state & !ABBREVIATED;
            if active[..i].iter().any(|&old| old & !ABBREVIATED == node) {
                continue;
            }
            let n = d.nodes[node as usize];
            if n.term_len > 0 {
                self.push(HeapItem {
                    rank: d.terminals[n.term_start as usize],
                    source: TERMINAL | n.term_start,
                })?;
            }
        }
        Ok(limited)
    }
    pub(crate) fn has_matches(&self) -> bool {
        self.root_len > 0
    }
    pub(crate) fn reset_tolerant(&mut self, d: &Dictionary, input: &str, flags: u32) -> bool {
        self.len = 0;
        self.root_len = 0;
        // Correction tiers recall complete dictionary terminals, never their
        // unchecked suffix completions. Ordinary completion is a later tier.
        self.completions = true;
        if flags == 0
            || input.is_empty()
            || input.bytes().filter(|&b| b != b'\'').count() > d.max_letters + 2
        {
            return false;
        }
        let mut limited = false;
        let mut penalties = [u8::MAX; MAX_ACTIVE_STATES];
        let mut scratch = TolerantScratch::new();
        let traversal = d.tolerant_bounded(
            input,
            TolerantQuery {
                start: 0,
                flags,
                max_cost: 12,
                reachable_ends: 1u64 << input.len(),
            },
            &mut scratch,
            |node, end, cost| {
                if end != input.len() || cost == 0 {
                    return;
                }
                if let Some(at) = self.roots[..self.root_len]
                    .iter()
                    .position(|&old| old == node)
                {
                    penalties[at] = penalties[at].min(cost);
                    return;
                }
                if self.root_len == MAX_ACTIVE_STATES {
                    limited = true;
                    return;
                }
                self.roots[self.root_len] = node;
                penalties[self.root_len] = cost;
                self.root_len += 1;
            },
        );
        for (i, &penalty) in penalties.iter().enumerate().take(self.root_len) {
            let n = d.nodes[self.roots[i] as usize];
            if n.term_len > 0 {
                limited |= self
                    .push(HeapItem {
                        rank: d.terminals[n.term_start as usize] | (u32::from(penalty) << 18),
                        source: TERMINAL | n.term_start,
                    })
                    .is_err();
            }
        }
        limited || traversal
    }
    pub fn next(&mut self, d: &Dictionary) -> Result<Option<u32>, LookupError> {
        loop {
            if self.len == 0 && !self.completions {
                self.completions = true;
                for i in 0..self.root_len {
                    let source = self.roots[i];
                    self.push(HeapItem {
                        rank: d.nodes[source as usize].best,
                        source,
                    })?;
                }
            }
            let Some(item) = self.pop() else {
                return Ok(None);
            };
            if item.source & TERMINAL != 0 {
                let next = (item.source & !TERMINAL) + 1;
                let rank = d.terminals[next as usize];
                if rank != NONE {
                    self.push(HeapItem {
                        rank: rank | (item.rank & !0x3ffff),
                        source: TERMINAL | next,
                    })?;
                }
                return Ok(Some(item.rank & 0x3ffff));
            }
            let n = d.nodes[item.source as usize];
            if n.term_len > 0 {
                self.push(HeapItem {
                    rank: d.terminals[n.term_start as usize],
                    source: TERMINAL | n.term_start,
                })?;
            }
            for e in d.edges_for(n) {
                self.push(HeapItem {
                    rank: d.nodes[e.target as usize].best,
                    source: e.target,
                })?;
            }
        }
    }
}
pub(crate) fn valid_pinyin(input: &str) -> bool {
    input.len() <= MAX_PINYIN_BYTES
        && !input.starts_with('\'')
        && !input.contains("''")
        && input.bytes().all(|b| b.is_ascii_alphabetic() || b == b'\'')
}
pub(crate) fn valid_input(input: &str) -> bool {
    input.len() <= MAX_INPUT_BYTES
        && !input.starts_with('\'')
        && !input.contains("''")
        && input.bytes().all(|b| b.is_ascii_alphabetic() || b == b'\'')
}
pub(crate) fn crc32(bytes: &[u8]) -> u32 {
    const TABLE: [u32; 256] = {
        let mut table = [0; 256];
        let mut i = 0;
        while i < 256 {
            let mut x = i as u32;
            let mut j = 0;
            while j < 8 {
                x = (x >> 1) ^ if x & 1 != 0 { 0xedb88320 } else { 0 };
                j += 1;
            }
            table[i] = x;
            i += 1;
        }
        table
    };
    let mut crc = !0u32;
    for &b in bytes {
        crc = (crc >> 8) ^ TABLE[((crc ^ u32::from(b)) & 255) as usize];
    }
    !crc
}

#[cfg(test)]
mod boundary_index_tests {
    use super::*;

    /// The prefilter must never invent or hide a membership. This pins the
    /// prefiltered index against a plain `HashSet` oracle over the real shipped
    /// lexicon, then over codes that are *not* in it (including near-misses that
    /// differ by one scalar, which is where a naive low-bit filter would alias).
    #[test]
    fn prefiltered_index_agrees_with_a_plain_set_on_every_encoding() {
        let source = include_str!("../../../data/daily.tsv");
        let d = Dictionary::from_tsv(source).unwrap();

        // Every dictionary text of two to six scalars, re-encoded independently of
        // the index that was built during construction.
        let mut oracle: HashSet<u128> = HashSet::new();
        let mut probes: Vec<u128> = Vec::new();
        for id in 0..d.entry_count() as u32 {
            let text = d.entry(id).text;
            let mut code = 0u128;
            let mut count = 0;
            for c in text.chars() {
                count += 1;
                code = (code << 21) | u128::from(u32::from(c) + 1);
            }
            if (2..=6).contains(&count) {
                // The same text under several pronunciations yields the same code,
                // so membership is a set question, not a per-entry one.
                oracle.insert(code);
                probes.push(code);
            }
        }
        assert!(!oracle.is_empty());
        for &code in &probes {
            assert!(d.boundary_words.contains(code), "index lost a member");
        }

        // Near-misses: bump one scalar of a real member so the encoding is a
        // different code but adjacent in bit space. None of these may be reported
        // present unless it really is a member.
        let mut false_positives = 0usize;
        for &code in probes.iter().take(4096) {
            for delta in [1u128, 2, 1 << 21, 1 << 42] {
                let probe = code.wrapping_add(delta);
                let expected = oracle.contains(&probe);
                let actual = d.boundary_words.contains(probe);
                assert_eq!(
                    actual, expected,
                    "disagreement on perturbed code {probe:#x}"
                );
                false_positives += usize::from(actual);
            }
        }
        // A prefilter that always said "yes" would pass the loop above while
        // making the prefilter useless; require that it actually rejects.
        assert!(
            false_positives * 8 < probes.len().min(4096),
            "prefilter admits nearly everything ({false_positives} of {})",
            probes.len().min(4096) * 4
        );
        assert_eq!(d.boundary_words.filter.len() * 64, BOUNDARY_FILTER_BITS);
    }

    /// `attests_boundary` is the only caller, and it walks suffixes of `left`
    /// against prefixes of `right`. Pin it against a direct oracle so the
    /// prefilter cannot change which joins count as attested.
    #[test]
    fn boundary_attestation_matches_a_direct_encoding_oracle() {
        let source = include_str!("../../../data/daily.tsv");
        let d = Dictionary::from_tsv(source).unwrap();
        let mut oracle: HashSet<u128> = HashSet::new();
        for id in 0..d.entry_count() as u32 {
            let text = d.entry(id).text;
            let mut code = 0u128;
            let mut count = 0;
            for c in text.chars() {
                count += 1;
                code = (code << 21) | u128::from(u32::from(c) + 1);
            }
            if (2..=6).contains(&count) {
                oracle.insert(code);
            }
        }
        let direct = |left: &str, right: &str| {
            for (start, _) in left.char_indices().rev().take(3) {
                let mut code = left[start..]
                    .chars()
                    .fold(0u128, |v, c| (v << 21) | u128::from(u32::from(c) + 1));
                for c in right.chars().take(3) {
                    code = (code << 21) | u128::from(u32::from(c) + 1);
                    if oracle.contains(&code) {
                        return true;
                    }
                }
            }
            false
        };
        for (left, right) in [
            ("我", "喜欢"),
            ("你", "好"),
            ("映射", "声"),
            ("壅塞", "不通"),
            ("中", "国"),
            ("张", "三"),
            ("完全", "没有"),
            ("啊", "吧"),
            ("数据库", "查询"),
            ("孤", "舟"),
        ] {
            assert_eq!(
                d.attests_boundary(left, right),
                direct(left, right),
                "{left}+{right}"
            );
        }
    }

    /// I16 added an adjacency prefilter in front of the exact probes: it answers
    /// `false` from one resident bit when the pair straddling the join occurs
    /// inside no boundary word. That is a necessary condition, so it may only
    /// short-circuit answers the exact walk would also have given as `false`.
    ///
    /// The ten hand-picked pairs above cannot catch a filter that is right on
    /// curated examples and wrong in general, so this sweeps the shipped lexicon
    /// against itself — the pairs where real joins live — and against perturbed
    /// partners that deliberately misalign the straddling pair.
    #[test]
    fn adjacency_gate_rejects_only_joins_the_exact_walk_also_rejects() {
        let source = include_str!("../../../data/daily.tsv");
        let d = Dictionary::from_tsv(source).unwrap();
        let words: Vec<&str> = (0..d.entry_count() as u32)
            .map(|id| d.entry(id).text)
            .collect();
        let (mut checked, mut rejected) = (0usize, 0usize);
        for (at, &left) in words.iter().enumerate() {
            // A stride keeps the sweep to a few seconds while still covering every
            // word length and every script range in the lexicon.
            if at % 13 != 0 {
                continue;
            }
            for &right in words.iter().skip(at).take(4) {
                let gated = d.attests_boundary(left, right);
                let exact = d.boundary_probe_unfiltered(left, right);
                assert_eq!(gated, exact, "gated={gated} exact={exact} {left}+{right}");
                checked += 1;
                rejected += usize::from(!gated);
            }
            // A partner whose last scalar is replaced: the straddling pair changes,
            // which is precisely the case the gate is meant to decide.
            if let Some(head) = left.chars().next() {
                let mismatched: String = std::iter::once(head)
                    .chain("的".chars())
                    .chain(left.chars().skip(2))
                    .collect();
                let gated = d.attests_boundary(left, &mismatched);
                assert_eq!(gated, d.boundary_probe_unfiltered(left, &mismatched));
                checked += 1;
                rejected += usize::from(!gated);
            }
        }
        assert!(checked > 2_000, "sweep too small: {checked}");
        // A gate that always answered "go ahead" would pass the equality checks
        // while removing none of the work it exists to remove.
        assert!(
            rejected * 2 > checked,
            "gate rejects too little: {rejected}/{checked}"
        );
        // The gate is only worth its 64 KiB if a *rejecting* answer really does come
        // from one bit rather than the exact walk. Assert the filter's own occupancy
        // and disagreement rate, so a hash that silently maps most scalars to the
        // same slot — which would leave every answer a false positive — fails here
        // instead of quietly restoring the old cost.
        let words: Vec<&str> = (0..d.entry_count() as u32)
            .map(|id| d.entry(id).text)
            .collect();
        let mut filter_says_yes = 0usize;
        let mut filter_total = 0usize;
        for (at, &left) in words.iter().enumerate() {
            if at % 101 != 0 {
                continue;
            }
            let (Some(l), Some(r)) = (
                left.chars().next_back(),
                words[at + 1 % words.len()].chars().next(),
            ) else {
                continue;
            };
            filter_total += 1;
            filter_says_yes += usize::from(d.adjacency.may_contain(u32::from(l), u32::from(r)));
        }
        let set_bits: u32 = d.adjacency.bits.iter().map(|w| w.count_ones()).sum();
        assert_eq!(
            d.adjacency.bits.len() * 64,
            ADJACENCY_FILTER_BITS,
            "filter size changed"
        );
        // The shipped lexicon has ~179k distinct internal pairs, which occupy 28.9%
        // of the 2^19 bits. That is the honest occupancy of a filter sized for this
        // lexicon, not saturation: a *broken* hash (the one this test was written
        // after) collapsed the left scalar onto 7 bits and drove occupancy to 99.9%,
        // which is what the ceiling below is set to catch.
        assert!(
            set_bits * 3 < ADJACENCY_FILTER_BITS as u32,
            "filter is saturated: {set_bits} of {ADJACENCY_FILTER_BITS} bits set"
        );
        // The sampled pairs above are arbitrary adjacent dictionary words, which are
        // *less* favourable than the joins the decoder actually probes; on the real
        // transition calls this filter rejects 66.5%. Requirement here is only that it
        // clearly beats a coin flip on the harsher sample, which a filter that had
        // lost most of a scalar to a bad mix (the failure this test was written after)
        // cannot do.
        assert!(
            filter_says_yes * 2 < filter_total,
            "filter admits nearly every probe: {filter_says_yes}/{filter_total}"
        );
    }
}
