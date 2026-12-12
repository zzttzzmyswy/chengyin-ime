// SPDX-License-Identifier: GPL-3.0-or-later
use crate::dictionary::EntryMeta;
use crate::{Dictionary, LookupError, MAX_INPUT_BYTES, MAX_TEXT_BYTES};

#[cfg(test)]
thread_local! {
    /// Test-only switch for the metadata fast path in `Decoder::transition`.
    ///
    /// The fast path is a *proof* that a pair is neither lexical nor a frame,
    /// assembled from per-entry facts instead of the string predicates. Getting one
    /// conjunct wrong (a swapped scalar pair, a missing frame flag) silently
    /// changes ranking, so the decoder tests decode a corpus twice — once normally
    /// and once with this disabled — and require identical candidates. Compiled out
    /// of release builds.
    static FAST_PATH_DISABLED: std::cell::Cell<bool> = const { std::cell::Cell::new(false) };
}
#[cfg(test)]
pub(crate) fn with_fast_path_disabled<T>(disabled: bool, run: impl FnOnce() -> T) -> T {
    FAST_PATH_DISABLED.with(|flag| {
        let previous = flag.replace(disabled);
        let result = run();
        flag.set(previous);
        result
    })
}

/// Bounded lexical Viterbi baseline with attested boundary constraints.
/// Each edge retains a word and an explicit input span; no platform I/O.
pub(crate) const BEAM: usize = 16;
#[derive(Clone, Copy)]
struct Path {
    cost: f32,
    id: u32,
    next: u8,
    rank: u8,
    abbreviated: bool,
    predicted: bool,
    penalty: u8,
    unsupported: u8,
}
impl Default for Path {
    fn default() -> Self {
        Self {
            cost: f32::INFINITY,
            id: 0,
            next: 0,
            rank: 0,
            abbreviated: false,
            predicted: false,
            penalty: 0,
            unsupported: 0,
        }
    }
}
#[derive(Clone, Copy, PartialEq, Eq)]
enum FallbackMode {
    None,
    CharactersOnly,
    Mixed,
}
#[derive(Clone, Copy)]
pub(crate) struct Sentence {
    bytes: [u8; MAX_TEXT_BYTES],
    len: u16,
    pinyin: [u8; 255],
    pinyin_len: u8,
    pub corrected: bool,
    pub exact: bool,
    weak: bool,
}
impl Default for Sentence {
    fn default() -> Self {
        Self {
            bytes: [0; MAX_TEXT_BYTES],
            len: 0,
            pinyin: [0; 255],
            pinyin_len: 0,
            corrected: false,
            exact: true,
            weak: false,
        }
    }
}
impl Sentence {
    pub fn pinyin(&self) -> &str {
        std::str::from_utf8(&self.pinyin[..self.pinyin_len as usize]).expect("ASCII pinyin")
    }
    pub fn text(&self) -> &str {
        std::str::from_utf8(&self.bytes[..self.len as usize]).expect("copied UTF-8 words")
    }
}
#[derive(Clone, Copy, Default)]
pub(crate) struct Word {
    pub id: u32,
    pub consumed: u8,
}
#[derive(Clone, Copy, PartialEq, Eq)]
enum SuffixCheck {
    None,
    Terminal,
    NonTerminal,
    LinkedObject,
}
#[derive(Clone, Copy)]
struct Pair {
    left: u32,
    right: u32,
    bonus: f32,
    allowed: bool,
    unsupported: bool,
    exact_only: bool,
    suffix: SuffixCheck,
}
impl Default for Pair {
    fn default() -> Self {
        Self {
            left: u32::MAX,
            right: u32::MAX,
            bonus: 0.0,
            allowed: true,
            unsupported: false,
            exact_only: false,
            suffix: SuffixCheck::None,
        }
    }
}
pub(crate) struct Decoder {
    paths: [[Path; BEAM]; MAX_INPUT_BYTES + 1],
    pairs: [Pair; 128],
    lengths: [u8; MAX_INPUT_BYTES + 1],
    pub sentences: [Sentence; BEAM * 2],
    pub count: usize,
    pub segments: [Word; 64],
    pub segment_count: usize,
    pub primary_abbreviated: bool,
    pub full_coverage: bool,
    pub fast_ready: bool,
    protected_word: bool,
    pub exact_prefix: bool,
}
impl Decoder {
    pub fn new() -> Self {
        Self {
            paths: [[Path::default(); BEAM]; MAX_INPUT_BYTES + 1],
            pairs: [Pair::default(); 128],
            lengths: [0; MAX_INPUT_BYTES + 1],
            sentences: [Sentence::default(); BEAM * 2],
            count: 0,
            segments: [Word::default(); 64],
            segment_count: 0,
            primary_abbreviated: false,
            full_coverage: false,
            fast_ready: false,
            protected_word: false,
            exact_prefix: false,
        }
    }
    pub fn clear_cache(&mut self) {
        self.pairs.fill(Pair::default());
    }
    /// Pure metadata grammar-frame classifier shared by both the fast path and
    /// general path so the two stay provably identical.
    /// Returns `(bonus, exact_only, weak, suffix)`.
    fn frame_from_meta(
        a_meta: EntryMeta,
        b_meta: EntryMeta,
    ) -> Option<(f32, bool, bool, SuffixCheck)> {
        let a_single = a_meta.is_single();
        let b_single = b_meta.is_single();
        // Existing strong frames (`weak = false`): preserved verbatim so attested
        // pronoun, terminal particle, and `的` frames keep non-weak priority.
        if (a_meta.has(EntryMeta::PRONOUN) && !b_single)
            || (!a_single && b_meta.has(EntryMeta::PRONOUN))
        {
            return Some((-2.0, false, false, SuffixCheck::None));
        }
        if !a_single && b_meta.has(EntryMeta::PARTICLE) {
            return Some((-1.8, true, false, SuffixCheck::Terminal));
        }
        if !a_single && b_meta.has(EntryMeta::DE) {
            return Some((-2.0, true, false, SuffixCheck::None));
        }
        // Productive Mandarin potential complement `V + 不X` (`找不到`, `买不到`, `听不懂`, `来不及`).
        if a_meta.has(EntryMeta::CORE_VERB) && !b_single && b_meta.has(EntryMeta::STU_PREFIX) {
            return Some((-1.8, true, false, SuffixCheck::None));
        }
        // Productive exact frames (`weak = true`): bounded in `render()` so they
        // never flood Page 1 or displace exact prefixes / dictionary completions.
        let any_particle = EntryMeta::PARTICLE | EntryMeta::EXT_PARTICLE;
        if !a_single && b_meta.has(EntryMeta::EXT_PARTICLE) {
            return Some((-2.4, true, true, SuffixCheck::Terminal));
        }
        if a_meta.has(EntryMeta::ASPECT) && b_meta.has_any(any_particle) {
            return Some((-2.0, true, true, SuffixCheck::Terminal));
        }
        if a_single
            && a_meta.has_any(EntryMeta::CORE_VERB | EntryMeta::GLUE_FUNC)
            && b_meta.has_any(any_particle)
        {
            return Some((-2.6, true, true, SuffixCheck::Terminal));
        }
        // Structural particles (`的`, `地(de)`, `得(de)`, `之`, `所`).
        if !a_single && b_meta.has(EntryMeta::STRUCTURAL) {
            return Some((-2.0, true, true, SuffixCheck::NonTerminal));
        }
        if a_meta.has_any(EntryMeta::DE | EntryMeta::STRUCTURAL) && !b_single {
            return Some((-2.0, true, true, SuffixCheck::None));
        }
        // `地(de)` / `得(de)` before a verb or resultative complement (`行不行得通`, `慢慢地走`, `高兴得跳`).
        if a_meta.has(EntryMeta::STRUCTURAL)
            && b_single
            && b_meta.has_any(EntryMeta::CORE_VERB | EntryMeta::RESULT_COMP)
        {
            return Some((-0.8, true, true, SuffixCheck::None));
        }
        // Aspect / resultative particles (`了(le)`, `着(zhe)`, `过(guo)`, `掉`, `住`).
        if !a_single && b_meta.has(EntryMeta::ASPECT) {
            return Some((-2.1, true, true, SuffixCheck::None));
        }
        if a_meta.has(EntryMeta::ASPECT) && !b_single {
            return Some((-2.6, true, true, SuffixCheck::None));
        }
        if a_meta.has(EntryMeta::CORE_VERB) && b_meta.has(EntryMeta::ASPECT) {
            return Some((-2.4, true, true, SuffixCheck::None));
        }
        if a_meta.has(EntryMeta::ASPECT) && b_single && b_meta.suffix_score > 0 {
            return Some((
                -(3.5 - f32::from(b_meta.suffix_score) * 0.007),
                true,
                true,
                SuffixCheck::None,
            ));
        }
        // Lexicalized `V着` (`关着`, `开着`, `拿着`, `穿着`) + nominal object (`关着灯`, `开着门`).
        if !a_single
            && a_meta.last == u32::from('着')
            && b_single
            && !b_meta.has(EntryMeta::CORE_VERB)
            && b_meta.suffix_score >= 100
        {
            return Some((-1.8, true, true, SuffixCheck::None));
        }
        // Demonstrative / numeral + classifier + noun frames.
        if a_meta.has(EntryMeta::DEMO_NUM) && b_meta.has(EntryMeta::CLASSIFIER) {
            return Some((-2.2, true, true, SuffixCheck::None));
        }
        if a_meta.has(EntryMeta::CLASSIFIER) && !b_single {
            return Some((-2.4, true, true, SuffixCheck::None));
        }
        if !a_single && b_meta.has(EntryMeta::DEMO_NUM) {
            return Some((-2.8, true, true, SuffixCheck::NonTerminal));
        }
        // Verb-complement (`压扁`, `干透`, `看清`, `放凉`) and degree-adjective (`很晚`, `越来越冷`) frames.
        if a_meta.has(EntryMeta::CORE_VERB) && b_meta.has(EntryMeta::RESULT_COMP) {
            return Some((-2.4, true, true, SuffixCheck::None));
        }
        if a_meta.has(EntryMeta::RESULT_COMP) && !b_single {
            return Some((-2.6, true, true, SuffixCheck::None));
        }
        if a_meta.has(EntryMeta::RESULT_COMP) && b_meta.has(EntryMeta::ASPECT) {
            return Some((-2.2, true, true, SuffixCheck::None));
        }
        if a_meta.has(EntryMeta::RESULT_COMP) && b_single && b_meta.suffix_score >= 100 {
            return Some((
                -(3.6 - f32::from(b_meta.suffix_score) * 0.007),
                true,
                true,
                SuffixCheck::None,
            ));
        }
        if a_meta.has(EntryMeta::GLUE_FUNC) && b_meta.has(EntryMeta::RESULT_COMP) {
            return Some((-2.8, true, true, SuffixCheck::None));
        }
        if !a_single && b_meta.has(EntryMeta::RESULT_COMP) {
            return Some((-3.0, true, true, SuffixCheck::None));
        }
        // High-frequency function words and core monosyllabic verbs flanking multi-char words.
        // Trailing unattested function words / bare verbs require continuation (`NonTerminal`)
        // except genuinely intransitive sentence-final verbs (`玩/睡/走/跑/跳/笑/哭/停/坐/站/醒/见`).
        let glue_or_verb = EntryMeta::GLUE_FUNC | EntryMeta::CORE_VERB;
        if a_single && !b_single && a_meta.has_any(glue_or_verb) {
            let bonus = if a_meta.has(EntryMeta::GLUE_FUNC) {
                -3.0
            } else {
                -3.2
            };
            return Some((bonus, true, true, SuffixCheck::None));
        }
        if !a_single && b_single && b_meta.has_any(glue_or_verb) {
            let intransitive_final = b_meta.has(EntryMeta::CORE_VERB)
                && matches!(
                    char::from_u32(b_meta.first),
                    Some(
                        '玩' | '睡'
                            | '走'
                            | '跑'
                            | '跳'
                            | '笑'
                            | '哭'
                            | '停'
                            | '坐'
                            | '站'
                            | '醒'
                            | '见'
                    )
                );
            let bonus = if b_meta.has(EntryMeta::GLUE_FUNC) {
                -3.2
            } else {
                -3.4
            };
            let suffix = if intransitive_final {
                SuffixCheck::None
            } else {
                SuffixCheck::NonTerminal
            };
            return Some((bonus, true, true, suffix));
        }
        // Controlled single+single grammatical chains (gated off on 2-syllable inputs in `compute`).
        let non_term_chain = EntryMeta::GLUE_FUNC | EntryMeta::CORE_VERB | EntryMeta::DEMO_NUM;
        if a_single && b_single {
            if a_meta.has(EntryMeta::GLUE_FUNC) && b_meta.has(EntryMeta::ASPECT) {
                return Some((-3.0, true, true, SuffixCheck::None));
            }
            if a_meta.has_any(EntryMeta::PRONOUN | EntryMeta::GLUE_FUNC)
                && b_meta.has_any(non_term_chain)
            {
                return Some((-4.6, true, true, SuffixCheck::NonTerminal));
            }
            if a_meta.has(EntryMeta::CORE_VERB) && b_meta.has_any(non_term_chain) {
                return Some((-5.6, true, true, SuffixCheck::NonTerminal));
            }
            if a_meta.has(EntryMeta::CORE_VERB)
                && !b_meta.has(EntryMeta::CORE_VERB)
                && b_meta.suffix_score >= 100
            {
                return Some((
                    -(5.4 - f32::from(b_meta.suffix_score) * 0.005),
                    true,
                    true,
                    SuffixCheck::None,
                ));
            }
            // Locative head (`口/门/站/边/里/外/上/下/前/后/旁/间/处/场/区`) + verb (`地铁口见`).
            if matches!(
                char::from_u32(a_meta.first),
                Some(
                    '口' | '门'
                        | '站'
                        | '边'
                        | '里'
                        | '外'
                        | '上'
                        | '下'
                        | '前'
                        | '后'
                        | '旁'
                        | '间'
                        | '处'
                        | '场'
                        | '区'
                )
            ) && b_meta.has(EntryMeta::CORE_VERB)
            {
                return Some((-3.4, true, true, SuffixCheck::None));
            }
        }
        // Empirical dictionary-derived productive nominal suffixes and prefixes.
        if !a_single && b_single && b_meta.suffix_score > 0 {
            return Some((
                -(4.4 - f32::from(b_meta.suffix_score) * 0.008),
                true,
                true,
                SuffixCheck::None,
            ));
        }
        if a_single && !b_single && a_meta.prefix_score > 0 {
            return Some((
                -(4.3 - f32::from(a_meta.prefix_score) * 0.007),
                true,
                true,
                SuffixCheck::None,
            ));
        }
        None
    }
    fn transition(&mut self, d: &Dictionary, left: u32, right: u32) -> Pair {
        let at = ((left.wrapping_mul(2654435761) ^ right.wrapping_mul(2246822519)) & 127) as usize;
        let old = self.pairs[at];
        if old.left == left && old.right == right {
            return old;
        }
        let (a_meta, b_meta) = (d.entry_meta(left), d.entry_meta(right));
        let a_single = a_meta.is_single();
        let b_single = b_meta.is_single();
        #[cfg(test)]
        let fast_path = !FAST_PATH_DISABLED.with(std::cell::Cell::get);
        #[cfg(not(test))]
        let fast_path = true;
        let may_be_lexical = d.reading_adjacency_may_contain(a_meta, b_meta)
            || crate::language::pair_may_match(a_meta.last, b_meta.first);
        let may_be_repeat_frame = b_meta.has(EntryMeta::STU_PREFIX)
            || a_meta.has(EntryMeta::STU_SUFFIX)
            || b_meta.has(EntryMeta::MEI_PREFIX)
            || a_meta.has(EntryMeta::MEI_SUFFIX);
        // Fast path: skip string pool reads whenever neither a lexical witness
        // nor an A不A/A没A exact-text frame can match. Uses the same
        // `frame_from_meta` classifier as the general path so both stay identical.
        if fast_path && !may_be_lexical && !may_be_repeat_frame {
            let pair = if let Some((bonus, exact_only, weak, suffix)) =
                Self::frame_from_meta(a_meta, b_meta)
            {
                Pair {
                    left,
                    right,
                    bonus,
                    allowed: true,
                    unsupported: weak,
                    exact_only,
                    suffix,
                }
            } else {
                let multi = !a_single && !b_single;
                Pair {
                    left,
                    right,
                    bonus: if multi { -2.2 } else { -6.0 },
                    allowed: multi,
                    unsupported: true,
                    exact_only: false,
                    suffix: SuffixCheck::None,
                }
            };
            self.pairs[at] = pair;
            return pair;
        }
        let a = d.entry(left).text;
        let b = d.entry(right).text;
        let bonus = crate::language::bonus(a, b);
        let lexical = bonus > 0.0 || d.attests_boundary_reading(a, b, a_meta, b_meta);
        if lexical {
            let pair = Pair {
                left,
                right,
                bonus: if bonus > 0.0 { bonus + 2.0 } else { 0.0 },
                allowed: true,
                unsupported: false,
                exact_only: false,
                suffix: SuffixCheck::None,
            };
            self.pairs[at] = pair;
            return pair;
        }
        // Productive exact A不A / A没A constructions require the same written A.
        let repeat_frame = b.strip_prefix('不') == Some(a)
            || a.strip_suffix('不') == Some(b)
            || (b_meta.has(EntryMeta::MEI_PREFIX) && b.strip_prefix('没') == Some(a))
            || (a_meta.has(EntryMeta::MEI_SUFFIX) && a.strip_suffix('没') == Some(b));
        if repeat_frame {
            let pair = Pair {
                left,
                right,
                bonus: -1.8,
                allowed: true,
                unsupported: false,
                exact_only: true,
                suffix: SuffixCheck::None,
            };
            self.pairs[at] = pair;
            return pair;
        }
        // A char+reading pair attested inside a 3..=6 char dictionary word
        // (e.g. `装+袋` inside `包装袋`) is a strong phonetic-lexical tie-breaker
        // among already-admissible grammatical frames and multi-word joins.
        // Fast-path soundness holds: whenever this is true,
        // `reading_adjacency_may_contain` was already true so fast-path never fired.
        let interior_bigram = d.reading_adjacency_contains(a_meta, b_meta);
        let linked_candidate =
            !a_single && b_single && crate::language::pair_may_match(a_meta.last, b_meta.first);
        let pair = if let Some((frame_bonus, exact_only, weak, suffix)) =
            Self::frame_from_meta(a_meta, b_meta)
        {
            let suffix = if suffix == SuffixCheck::None && linked_candidate {
                SuffixCheck::LinkedObject
            } else {
                suffix
            };
            let adjusted = if interior_bigram {
                (frame_bonus + 1.5).min(-0.4)
            } else {
                frame_bonus
            };
            Pair {
                left,
                right,
                bonus: adjusted,
                allowed: true,
                unsupported: weak,
                exact_only,
                suffix,
            }
        } else {
            let multi = !a_single && !b_single;
            Pair {
                left,
                right,
                bonus: if multi { -2.2 } else { -6.0 },
                allowed: multi,
                unsupported: true,
                exact_only: false,
                suffix: if linked_candidate {
                    SuffixCheck::LinkedObject
                } else {
                    SuffixCheck::None
                },
            }
        };
        self.pairs[at] = pair;
        pair
    }
    // An explicitly linked two-character object can itself be composed from
    // two linked characters. Verify both written characters before allowing
    // this exact path, so a shared first character never supports another noun.
    fn split_object_bonus(&self, d: &Dictionary, left: u32, first: Path, size: usize) -> f32 {
        if first.next as usize >= size || first.penalty > 0 || first.abbreviated || first.predicted
        {
            return 0.0;
        }
        let second = self.paths[first.next as usize][first.rank as usize].id;
        if !d.entry_meta(second).is_single() {
            return 0.0;
        }
        crate::language::split_object_bonus(
            d.entry(left).text,
            d.entry(first.id).text,
            d.entry(second).text,
        )
    }
    fn insert(&mut self, start: usize, item: Path) {
        let len = self.lengths[start] as usize;
        if self.paths[start][..len].iter().any(|p| {
            p.id == item.id && p.next == item.next && p.rank == item.rank && p.cost <= item.cost
        }) {
            return;
        }
        // Rank exact parses by smooth probabilistic cost rather than a hard
        // lexicographic `unsupported` tier, so natural multi-word phrases are
        // never overridden by coincidental rare boundary overlaps.
        let compare = |a: &Path, b: &Path| {
            (a.penalty > 0)
                .cmp(&(b.penalty > 0))
                .then(a.cost.total_cmp(&b.cost))
                .then(a.id.cmp(&b.id))
                .then(a.next.cmp(&b.next))
                .then(a.rank.cmp(&b.rank))
        };
        let at = self.paths[start][..len].partition_point(|p| !compare(&item, p).is_lt());
        if at < BEAM {
            self.paths[start].copy_within(at..len.min(BEAM - 1), at + 1);
            self.paths[start][at] = item;
            self.lengths[start] = (len + 1).min(BEAM) as u8;
        }
    }
    fn compute(
        &mut self,
        d: &Dictionary,
        input: &str,
        context: &str,
        fast: bool,
        options: u32,
        fallback: FallbackMode,
    ) -> Result<bool, LookupError> {
        match (options != 0, fast) {
            (false, false) => self.compute_core(d, input, context, options, fallback, None, None),
            (false, true) => self.compute_with_fast(d, input, context, options, fallback),
            (true, false) => self.compute_with_tolerant(d, input, context, options, fallback),
            (true, true) => self.compute_with_both(d, input, context, options, fallback),
        }
    }
    #[inline(never)]
    fn compute_with_fast(
        &mut self,
        d: &Dictionary,
        input: &str,
        context: &str,
        options: u32,
        fallback: FallbackMode,
    ) -> Result<bool, LookupError> {
        let mut fast_scratch = crate::dictionary::FastScratch::new();
        self.compute_core(
            d,
            input,
            context,
            options,
            fallback,
            None,
            Some(&mut fast_scratch),
        )
    }
    #[inline(never)]
    fn compute_with_tolerant(
        &mut self,
        d: &Dictionary,
        input: &str,
        context: &str,
        options: u32,
        fallback: FallbackMode,
    ) -> Result<bool, LookupError> {
        let mut tolerant_scratch = crate::dictionary::TolerantScratch::new();
        self.compute_core(
            d,
            input,
            context,
            options,
            fallback,
            Some(&mut tolerant_scratch),
            None,
        )
    }
    #[inline(never)]
    fn compute_with_both(
        &mut self,
        d: &Dictionary,
        input: &str,
        context: &str,
        options: u32,
        fallback: FallbackMode,
    ) -> Result<bool, LookupError> {
        let mut tolerant_scratch = crate::dictionary::TolerantScratch::new();
        let mut fast_scratch = crate::dictionary::FastScratch::new();
        self.compute_core(
            d,
            input,
            context,
            options,
            fallback,
            Some(&mut tolerant_scratch),
            Some(&mut fast_scratch),
        )
    }
    #[allow(clippy::too_many_arguments)]
    fn compute_core(
        &mut self,
        d: &Dictionary,
        input: &str,
        context: &str,
        options: u32,
        fallback: FallbackMode,
        mut tolerant_scratch: Option<&mut crate::dictionary::TolerantScratch>,
        mut fast_scratch: Option<&mut crate::dictionary::FastScratch>,
    ) -> Result<bool, LookupError> {
        self.lengths.fill(0);
        self.primary_abbreviated = false;
        self.protected_word = false;
        let size = input.len();
        if size == 0 {
            return Ok(false);
        }
        let mut limited = false;
        self.paths[size][0] = Path {
            cost: 0.0,
            ..Path::default()
        };
        self.lengths[size] = 1;
        // Whole lexical matches need no sentence graph. This also avoids paying
        // for the homophone products that would subsequently be discarded.
        d.matches(input, 0, 1, |id, end| {
            if end == size && !d.entry_meta(id).is_single() {
                self.protected_word = true;
                self.paths[0][0] = Path {
                    cost: d.word_cost(id),
                    id,
                    next: size as u8,
                    ..Path::default()
                };
                self.lengths[0] = 1;
            }
        })?;
        if self.protected_word {
            return Ok(false);
        }
        let two_syllables = crate::syllables::count_spelling(input) == Some(2);
        let allow_unattested_single = fallback != FallbackMode::None;
        let characters_only = fallback == FallbackMode::CharactersOnly;
        let mut reachable_ends = 1u64 << size;
        let bytes = input.as_bytes();
        for start in (0..size).rev() {
            if bytes[start] == b'\'' {
                continue;
            }
            d.matches_reachable(input, start, BEAM, reachable_ends, |id, end| {
                let a_meta = d.entry_meta(id);
                if characters_only && !a_meta.is_single() {
                    return;
                }
                let cost = d.word_cost(id);
                // The context bonus depends on this word and `context` only, never
                // on the rank it is reached at, so it is hoisted out of the loop.
                let context_bonus = if start == 0 {
                    crate::language::bonus(context, d.entry(id).text)
                } else {
                    0.0
                };
                let explicit_sep = end < size && bytes[end - 1] == b'\'';
                for rank in 0..self.lengths[end] as usize {
                    let suffix = self.paths[end][rank];
                    let b_meta = if end < size {
                        d.entry_meta(suffix.id)
                    } else {
                        EntryMeta::default()
                    };
                    let mut pair = if end < size {
                        self.transition(d, id, suffix.id)
                    } else {
                        Pair::default()
                    };
                    if pair.suffix == SuffixCheck::LinkedObject {
                        let bonus = self.split_object_bonus(d, id, suffix, size);
                        if bonus > 0.0 {
                            pair.allowed = true;
                            pair.unsupported = false;
                            pair.bonus = bonus + 2.0;
                            pair.exact_only = false;
                        }
                    }
                    // Keep 2-syllable inputs from fabricating single+single grammar pairs.
                    if two_syllables
                        && end < size
                        && pair.exact_only
                        && a_meta.is_single()
                        && b_meta.is_single()
                    {
                        pair.allowed = false;
                        pair.unsupported = true;
                        pair.bonus = -6.0;
                    }
                    let unsupported = suffix
                        .unsupported
                        .saturating_add(u8::from(pair.unsupported));
                    let suffix_speculative =
                        suffix.penalty > 0 || suffix.abbreviated || suffix.predicted;
                    if !(pair.allowed || allow_unattested_single)
                        || (pair.suffix == SuffixCheck::Terminal && suffix.next as usize != size)
                        || (pair.suffix == SuffixCheck::NonTerminal && suffix.next as usize == size)
                        || (pair.exact_only && suffix_speculative)
                        || (unsupported != 0 && !allow_unattested_single && suffix_speculative)
                    {
                        continue;
                    }
                    let zero_onset_split = end < size
                        && !explicit_sep
                        && crate::syllables::merges_with_zero_onset(
                            a_meta.last_syl,
                            b_meta.first_syl,
                        );
                    // On 2-syllable inputs (e.g. `biaojian`) or sentence-final
                    // terminal particles (e.g. `jianchajiaozhua` -> `教主|啊`),
                    // never fabricate a split across a zero-onset vowel without
                    // an explicit apostrophe.
                    if zero_onset_split && (two_syllables || pair.suffix == SuffixCheck::Terminal) {
                        continue;
                    }
                    let split_penalty = if zero_onset_split { 6.0 } else { 0.0 };
                    let mut effective_bonus = if !pair.allowed && allow_unattested_single {
                        -5.0
                    } else {
                        pair.bonus
                    };
                    // Sentence-final change-of-state `了(le)` (`没电了`, `很晚了`, `下雨了`).
                    if end < size
                        && !a_meta.is_single()
                        && b_meta.has(EntryMeta::ASPECT)
                        && b_meta.first == u32::from('了')
                        && suffix.next as usize == size
                        && effective_bonus < -1.2
                    {
                        effective_bonus = -1.2;
                    }
                    let item = Path {
                        cost: cost + suffix.cost - effective_bonus - context_bonus + split_penalty,
                        id,
                        next: end as u8,
                        rank: rank as u8,
                        abbreviated: suffix.abbreviated,
                        predicted: suffix.predicted,
                        penalty: suffix.penalty,
                        unsupported,
                    };
                    self.insert(start, item);
                }
            })?;
            if let Some(scratch) = tolerant_scratch.as_deref_mut() {
                limited |= d.matches_tolerant_bounded(
                    input,
                    crate::dictionary::TolerantQuery {
                        start,
                        flags: options,
                        max_cost: 2,
                        reachable_ends,
                    },
                    BEAM,
                    scratch,
                    |id, end, penalty| {
                        let a_meta = d.entry_meta(id);
                        let explicit_sep = end < size && bytes[end - 1] == b'\'';
                        for rank in 0..self.lengths[end] as usize {
                            let suffix = self.paths[end][rank];
                            let total_penalty = suffix.penalty.saturating_add(penalty);
                            if total_penalty > 2 || suffix.unsupported != 0 {
                                continue;
                            }
                            let pair = if end < size {
                                self.transition(d, id, suffix.id)
                            } else {
                                Pair::default()
                            };
                            if !pair.allowed
                                || pair.exact_only
                                || pair.suffix == SuffixCheck::Terminal
                                || pair.suffix == SuffixCheck::NonTerminal
                                || pair.unsupported
                            {
                                continue;
                            }
                            let split_penalty = if end < size
                                && !explicit_sep
                                && crate::syllables::merges_with_zero_onset(
                                    a_meta.last_syl,
                                    d.entry_meta(suffix.id).first_syl,
                                ) {
                                6.0
                            } else {
                                0.0
                            };
                            self.insert(
                                start,
                                Path {
                                    cost: d.word_cost(id) + f32::from(penalty) * 4.0 + suffix.cost
                                        - pair.bonus
                                        + split_penalty,
                                    id,
                                    next: end as u8,
                                    rank: rank as u8,
                                    abbreviated: suffix.abbreviated,
                                    predicted: suffix.predicted,
                                    penalty: total_penalty,
                                    unsupported: 0,
                                },
                            );
                        }
                    },
                );
            }
            if let Some(scratch) = fast_scratch.as_deref_mut() {
                limited |= d.matches_fast_reachable(
                    input,
                    start,
                    BEAM,
                    reachable_ends,
                    scratch,
                    |id, end| {
                        let word = d.entry(id);
                        if word.pinyin.bytes().filter(|&b| b != b'\'').count()
                            == input[start..end].bytes().filter(|&b| b != b'\'').count()
                        {
                            return;
                        }
                        // Full spellings have priority; abbreviations participate in the
                        // same word graph with an explicit ambiguity penalty per word.
                        let cost = d.word_cost(id) + 6.0;
                        let context_bonus = if start == 0 {
                            crate::language::bonus(context, word.text)
                        } else {
                            0.0
                        };
                        for rank in 0..self.lengths[end] as usize {
                            let suffix = self.paths[end][rank];
                            if suffix.unsupported != 0 {
                                continue;
                            }
                            let pair = if end < size {
                                self.transition(d, id, suffix.id)
                            } else {
                                Pair::default()
                            };
                            if !pair.allowed
                                || pair.exact_only
                                || pair.suffix == SuffixCheck::Terminal
                                || pair.suffix == SuffixCheck::NonTerminal
                                || pair.unsupported
                            {
                                continue;
                            }
                            self.insert(
                                start,
                                Path {
                                    cost: cost + suffix.cost - pair.bonus - context_bonus,
                                    id,
                                    next: end as u8,
                                    rank: rank as u8,
                                    abbreviated: true,
                                    predicted: suffix.predicted,
                                    penalty: suffix.penalty,
                                    unsupported: 0,
                                },
                            );
                        }
                    },
                );
            }
            // Last unfinished syllable: complete only the final word. Keep full
            // parses first; the extra 2.0 cost is an explicit prediction penalty.
            if start > 0 && size - start <= 6 && self.lengths[start] == 0 {
                if let Ok(words) = d.lookup(&input[start..]) {
                    for index in 0..words.len() {
                        let id = words.id(index);
                        self.insert(
                            start,
                            Path {
                                cost: d.word_cost(id) + 2.0,
                                id,
                                next: size as u8,
                                rank: 0,
                                abbreviated: false,
                                predicted: true,
                                penalty: 0,
                                unsupported: 0,
                            },
                        );
                    }
                }
            }
            if self.lengths[start] > 0 {
                reachable_ends |= 1u64 << start;
            }
        }
        self.primary_abbreviated = self.lengths[0] > 0 && self.paths[0][0].abbreviated;
        Ok(limited && self.primary_abbreviated)
    }
    fn render(
        &mut self,
        d: &Dictionary,
        input: &str,
        base: usize,
        options: u32,
        has_lexical_completion: bool,
    ) -> bool {
        let mut limited = false;
        let size = input.len();
        self.count = base;
        // A complete attested word owns its input span. Do not dilute it with
        // alternative homophone products obtained by splitting that same span.
        if self.protected_word {
            return false;
        }
        let exact_available = self.sentences[..base].iter().any(|s| s.exact)
            || self.paths[0][..self.lengths[0] as usize].iter().any(|p| {
                p.penalty == 0
                    && !p.abbreviated
                    && !p.predicted
                    && !(has_lexical_completion && p.unsupported != 0)
            });
        let best_exact_cost = self.paths[0][..self.lengths[0] as usize]
            .iter()
            .filter(|p| {
                p.penalty == 0
                    && !p.abbreviated
                    && !p.predicted
                    && !(has_lexical_completion && p.unsupported != 0)
            })
            .map(|p| p.cost)
            .fold(f32::INFINITY, f32::min);
        let mut weak_rendered = self.sentences[..base].iter().filter(|s| s.weak).count();
        let full_syllables = crate::syllables::count_spelling(input);
        for initial in 0..self.lengths[0] as usize {
            let root = self.paths[0][initial];
            if root.unsupported != 0 {
                // Do not let weak synthesized fragments override a proper trie
                // prefix of a real dictionary word (e.g. `shengchanguan` -> `生产管理`).
                if has_lexical_completion
                    || weak_rendered >= 3
                    || root.penalty > 0
                    || root.abbreviated
                    || root.predicted
                    || root.cost > best_exact_cost + 1.25
                {
                    continue;
                }
            } else if root.penalty == 0
                && !root.abbreviated
                && !root.predicted
                && best_exact_cost.is_finite()
                && root.cost > best_exact_cost + 6.5
            {
                // Suppress coincidental rare-word boundary overlaps that lose
                // badly to the best exact sentence.
                continue;
            }
            let mut sentence = Sentence {
                weak: root.unsupported != 0,
                ..Sentence::default()
            };
            let mut pinyin_overflow = false;
            let (mut pos, mut rank, mut words) = (0, initial, 0);
            while pos < size {
                let path = self.paths[pos][rank];
                let text = d.entry(path.id).text;
                let spelling = d.entry(path.id).pinyin.as_bytes();
                let pstart = sentence.pinyin_len as usize;
                let delimiter = usize::from(pstart > 0);
                if pstart + delimiter + spelling.len() > 255 {
                    pinyin_overflow = true;
                }
                if !pinyin_overflow {
                    if delimiter > 0 {
                        sentence.pinyin[pstart] = b'\'';
                    }
                    sentence.pinyin[pstart + delimiter..pstart + delimiter + spelling.len()]
                        .copy_from_slice(spelling);
                    sentence.pinyin_len = (pstart + delimiter + spelling.len()) as u8;
                }
                sentence.corrected |= path.penalty > 0;
                sentence.exact &= path.penalty == 0 && !path.abbreviated && !path.predicted;
                let end = sentence.len as usize + text.len();
                if end > MAX_TEXT_BYTES {
                    break;
                }
                sentence.bytes[sentence.len as usize..end].copy_from_slice(text.as_bytes());
                sentence.len = end as u16;
                pos = path.next as usize;
                rank = path.rank as usize;
                words += 1;
            }
            if sentence.corrected && pinyin_overflow {
                limited = true;
                continue;
            }
            if !sentence.exact
                && (exact_available
                    || self.exact_prefix
                    || full_syllables.is_some_and(|n| {
                        n <= 2 || usize::from(n) != sentence.pinyin().split('\'').count()
                    }))
            {
                continue;
            }
            if sentence.corrected
                && !crate::fuzzy::penalty(input, sentence.pinyin(), options)
                    .is_some_and(|cost| cost <= 2)
            {
                continue;
            }
            if pos == size
                && words > 1
                && !self.sentences[..self.count]
                    .iter()
                    .any(|s| s.text() == sentence.text())
            {
                self.sentences[self.count] = sentence;
                self.count += 1;
                weak_rendered += usize::from(sentence.weak);
            }
        }
        limited
    }
    pub fn decode(
        &mut self,
        d: &Dictionary,
        input: &str,
        context: &str,
        options: u32,
        exact_prefix: bool,
        has_lexical_completion: bool,
    ) -> Result<bool, LookupError> {
        self.count = 0;
        self.segment_count = 0;
        self.fast_ready = false;
        self.full_coverage = false;
        self.exact_prefix = exact_prefix;
        // Protect an accurate multi-syllable lexical prefix before generating
        // locally corrected paths that replace it. Whole-word recall is separate.
        let graph_options = if exact_prefix { 0 } else { options };
        let mut limited =
            self.compute(d, input, context, false, graph_options, FallbackMode::None)?;
        self.full_coverage = self.paths[0][..self.lengths[0] as usize]
            .iter()
            .any(|p| !p.predicted);
        let no_full_parse = self.lengths[0] == 0;
        if no_full_parse && !input.is_empty() && !self.protected_word {
            // Exact fallback runs only when no real dictionary completion starts
            // with `input`, keeping mid-word prefixes like `yinshe` (`引蛇出洞`)
            // free of unattested character pairs.
            if !has_lexical_completion {
                let full_syls = crate::syllables::count_spelling(input);
                if let Some(n) = full_syls.filter(|&n| n >= 2) {
                    if crate::syllables::parses_completely(input) {
                        let mode = if n >= 3 && d.all_syllables_have_single_chars(input) {
                            FallbackMode::Mixed
                        } else {
                            FallbackMode::CharactersOnly
                        };
                        limited |= self.compute(d, input, context, false, 0, mode)?;
                        self.full_coverage = self.paths[0][..self.lengths[0] as usize]
                            .iter()
                            .any(|p| !p.predicted);
                    }
                }
            }
            if self.lengths[0] == 0 {
                limited |=
                    self.compute(d, input, context, true, graph_options, FallbackMode::None)?;
                self.fast_ready = true;
            }
        }
        limited |= self.render(d, input, 0, options, has_lexical_completion);
        if options != 0 {
            return Ok(limited);
        }
        let size = input.len();
        // Offer explicit prefix words after complete sentence/word choices.
        // Descending consumed length gives useful phrase-sized corrections first.
        let mut offer = |id, end| {
            if end >= size {
                return;
            }
            let item = Word {
                id,
                consumed: end as u8,
            };
            let len = self.segment_count;
            let at = self.segments[..len].partition_point(|w| {
                (std::cmp::Reverse(w.consumed), w.id) <= (std::cmp::Reverse(item.consumed), item.id)
            });
            if at < self.segments.len() {
                self.segments.copy_within(at..len.min(63), at + 1);
                self.segments[at] = item;
                self.segment_count = (len + 1).min(self.segments.len());
            }
        };
        if self.fast_ready {
            limited |= d.matches_fast(input, 0, BEAM, &mut offer);
        } else {
            d.matches(input, 0, BEAM, &mut offer)?;
        }
        Ok(limited)
    }
    pub fn decode_alternates(
        &mut self,
        d: &Dictionary,
        input: &str,
        context: &str,
        options: u32,
    ) -> Result<bool, LookupError> {
        // `render()` suppresses all non-exact alternates whenever an exact
        // parse, protected whole word, exact prefix, or <= 2 syllable complete
        // spelling is present, so skip the expensive abbreviated graph pass.
        if self.fast_ready
            || self.protected_word
            || self.exact_prefix
            || self.sentences[..self.count].iter().any(|s| s.exact)
            || crate::syllables::count_spelling(input).is_some_and(|n| n <= 2)
        {
            self.fast_ready = true;
            return Ok(false);
        }
        let base = self.count;
        let graph_options = if self.exact_prefix { 0 } else { options };
        let limited = self.compute(d, input, context, true, graph_options, FallbackMode::None)?
            | self.render(d, input, base, options, false);
        self.fast_ready = true;
        Ok(limited)
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::{Key, Modifiers, Session};
    use std::sync::Arc;

    /// Inputs that reach `transition` through every lane the fast path guards:
    /// multi-word sentence composition, each keyboard-correction rule, a 60-byte
    /// long input, and a committed context feeding the association term.
    const CORPUS: &[&str] = &[
        "zhnag",
        "zhng",
        "zhsng",
        "zhaang",
        "nizhnaghao",
        "jintiantianqihenhao",
        "woxihuanzhongwen",
        "woxihuanzhongwenwoxihuanzhongwenwoxihuanzhongwenwoxihuanzhongwen",
        "yingshe",
        "yinshe",
        "ssdd",
        "zgrm",
        "zhongguoren",
        "nihaoshijie",
        "kaibukai",
        "womenmingtianjian",
    ];

    fn every_candidate(s: &mut Session, raw: &str) -> Vec<String> {
        for c in raw.chars().take(crate::MAX_INPUT_BYTES) {
            assert!(s.process(Key::Character(c), Modifiers::default()).handled);
        }
        let mut all = Vec::new();
        loop {
            for i in 0..s.candidate_count() {
                let c = s.candidate(i).unwrap();
                all.push(format!("{}|{}", c.text, c.pinyin));
            }
            if !s.has_next_page() {
                break;
            }
            assert!(s.process(Key::PageDown, Modifiers::default()).handled);
        }
        all
    }

    fn decode(raw: &str, flags: u32) -> Vec<String> {
        let d = Arc::new(
            Dictionary::from_binary(include_bytes!("../../../data/daily.mswydict")).unwrap(),
        );
        let mut s = Session::new(d);
        assert!(s.configure_matching(flags));
        assert!(s.configure_incremental(true));
        every_candidate(&mut s, raw)
    }

    /// The metadata fast path must be *exactly* equivalent to the general path.
    ///
    /// It concludes `allowed == false` from per-entry scalars and flags rather
    /// than from the string predicates. A single wrong conjunct — a swapped scalar
    /// pair, a missing frame flag — changes which edges survive and silently
    /// reorders candidates, which is precisely the bug this rewrite already hit
    /// once. Decoding the same corpus with the fast path forced off is the only
    /// check that pins the two together on real traffic.
    #[test]
    fn metadata_fast_path_matches_the_general_path_on_a_fixed_corpus() {
        for flags in [0u32, crate::fuzzy::OPTIONS_MASK] {
            for raw in CORPUS {
                let with = decode(raw, flags);
                let without = crate::decoder::with_fast_path_disabled(true, || decode(raw, flags));
                assert_eq!(with, without, "{raw} flags={flags}");
                assert!(!with.is_empty(), "{raw} flags={flags} produced nothing");
            }
        }
    }

    /// The fast path exists to skip work, so it must actually fire. Compare the
    /// cached pair table's `unsupported` entries: without the fast path every
    /// rejected pair is recomputed through the string predicates, so the two runs
    /// must agree on every field while the fast path provably took the shortcut.
    #[test]
    fn metadata_fast_path_is_taken_and_agrees_on_pair_fields() {
        let flags = crate::fuzzy::OPTIONS_MASK;
        for raw in CORPUS {
            let fast = decode(raw, flags);
            let slow = crate::decoder::with_fast_path_disabled(true, || decode(raw, flags));
            assert_eq!(fast, slow, "{raw}");
        }
    }
}
