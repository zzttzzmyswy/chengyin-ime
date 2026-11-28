// SPDX-License-Identifier: GPL-3.0-or-later
//! Both dictionaries run under the current production decoder. This isolates
//! data effects from code changes in the separate base-vs-candidate quality gate.
//! Set `CHENGYIN_BASE_DICTIONARY` and `CHENGYIN_REPORT_DIR`, then run
//! `cargo test --release --locked -p chengyin-core --test first_page_baseline -- --ignored --exact selectable_segments::review_selectable_segments`.
use super::{read_corpus, review_inputs, Dictionary, Key, Modifiers, Session, CONFIGS};
use std::collections::HashSet;
use std::fmt::Write as _;
use std::sync::Arc;

/// The user may omit syllable separators, but every separator they do type must
/// coincide with a canonical boundary. A consumed trailing separator separates
/// the selected word from the remaining preedit.
fn exact_spelling(typed: &str, pinyin: &str) -> bool {
    let mut canonical = pinyin.bytes().peekable();
    for key in typed.trim_end_matches('\'').bytes() {
        if key != b'\'' && canonical.peek() == Some(&b'\'') {
            canonical.next();
        }
        if canonical.next() != Some(key) {
            return false;
        }
    }
    canonical.next().is_none()
}

#[test]
fn explicit_separators_must_fall_on_exact_syllable_boundaries() {
    assert!(exact_spelling("xian", "xi'an"));
    assert!(exact_spelling("xi'an'", "xi'an"));
    assert!(!exact_spelling("xi'an", "xian"));
    assert!(!exact_spelling("x'ian", "xi'an"));
    assert!(!exact_spelling("xi", "xi'an"));
}

fn exact_segment<'a>(s: &'a Session, raw: &str, index: usize) -> Option<(&'a str, &'a str, usize)> {
    let span = s.candidate_consumed(index)?;
    if span == 0 || span >= raw.len() || !raw[span..].bytes().any(|b| b.is_ascii_alphabetic()) {
        return None;
    }
    let c = s.candidate(index)?;
    let han = |ch: char| {
        matches!(ch as u32,
        0x3400..=0x4dbf | 0x4e00..=0x9fff | 0xf900..=0xfaff | 0x20000..=0x2fa1f | 0x30000..=0x323af)
    };
    (c.text.chars().nth(1).is_some()
        && c.text.chars().all(han)
        && exact_spelling(&raw[..span], c.pinyin)
        && s.candidate_marks(index) == Some([0; 4]))
    .then_some((c.text, c.pinyin, span))
}

fn session(dict: &Arc<Dictionary>, incremental: bool, flags: u32) -> Session {
    let mut s = Session::new(Arc::clone(dict));
    assert!(s.configure(9, false, false));
    assert!(s.configure_incremental(incremental) && s.configure_matching(flags));
    s
}

fn compare(
    corpus: &[String],
    old: &Arc<Dictionary>,
    new: &Arc<Dictionary>,
    incremental: bool,
    flags: u32,
    label: &str,
) -> (String, String, usize) {
    let mode = if incremental { "incremental" } else { "staged" };
    let mut before = session(old, incremental, flags);
    let mut after = session(new, incremental, flags);
    let mut seen = HashSet::new();
    let (mut eligible, mut lost) = (0, 0);
    let mut details = String::new();
    for input in corpus {
        assert!(input.is_ascii());
        before.reset();
        after.reset();
        for (at, key) in input.char_indices() {
            assert!(
                before
                    .process(Key::Character(key), Modifiers::default())
                    .handled
            );
            assert!(
                after
                    .process(Key::Character(key), Modifiers::default())
                    .handled
            );
            let raw = &input[..=at];
            if !seen.insert(raw) {
                continue;
            }
            let Some((i, segment)) = (0..before.candidate_count())
                .find_map(|i| exact_segment(&before, raw, i).map(|c| (i, c)))
            else {
                continue;
            };
            eligible += 1;
            if (0..after.candidate_count()).any(|i| exact_segment(&after, raw, i) == Some(segment))
            {
                continue;
            }
            // Only a loss needs a second replay. Verify that the original slot really
            // selected this word and left exactly the suffix claimed in the report.
            let (text, pinyin, span) = segment;
            let mut replay = session(old, incremental, flags);
            for c in raw.chars() {
                replay.process(Key::Character(c), Modifiers::default());
            }
            assert_eq!(exact_segment(&replay, raw, i), Some(segment));
            assert!(replay.process(Key::Select(i), Modifiers::default()).handled);
            if incremental {
                assert_eq!((replay.commit(), replay.preedit()), (text, &raw[span..]));
            } else {
                assert!(replay.commit().is_empty());
                assert_eq!(replay.preedit(), format!("{text}{}", &raw[span..]));
            }
            let new_page: Vec<_> = (0..after.candidate_count())
                .map(|j| {
                    let c = after.candidate(j).unwrap();
                    format!(
                        "{}|{}|{}",
                        c.text,
                        c.pinyin,
                        after.candidate_consumed(j).unwrap()
                    )
                })
                .collect();
            writeln!(
                details,
                "{mode}\t{label}\t{raw}\t{input}\t{}\t{text}\t{pinyin}\t{span}\t{}",
                i + 1,
                new_page.join(" / ")
            )
            .unwrap();
            lost += 1;
        }
    }
    assert!(eligible > 0);
    let summary = format!(
        "{mode}\t{label}\t{}\t{eligible}\t{}\t{lost}\n",
        seen.len(),
        eligible - lost
    );
    (summary, details, lost)
}

#[test]
#[ignore = "compares two dictionary revisions across all unique corpus prefixes"]
fn review_selectable_segments() {
    let (old, new, dir) = review_inputs();
    let corpus = read_corpus();
    let mut summary =
        String::from("mode\tflags\tdistinct_prefixes\told_selectable\tretained\tlost\n");
    let mut details = String::from("mode\tflags\tprefix\tfirst_source_input\told_rank\ttext\tpinyin\tconsumed\tnew_page_text|pinyin|consumed\n");
    let mut losses = 0;
    std::thread::scope(|scope| {
        let mut workers = Vec::new();
        let (inputs, base, candidate) = (corpus.as_slice(), &old, &new);
        for incremental in [false, true] {
            for (label, flags) in CONFIGS {
                workers
                    .push(scope.spawn(move || {
                        compare(inputs, base, candidate, incremental, flags, label)
                    }));
            }
        }
        for worker in workers {
            let (row, cases, count) = worker.join().unwrap();
            summary.push_str(&row);
            details.push_str(&cases);
            losses += count;
        }
    });
    std::fs::write(dir.join("selectable-segment-summary.tsv"), &summary).unwrap();
    std::fs::write(dir.join("selectable-segment-losses.tsv"), details).unwrap();
    println!("{summary}");
    assert_eq!(
        losses, 0,
        "see selectable-segment-losses.tsv for the old choice and new page"
    );
}

#[test]
fn another_word_or_a_different_reading_does_not_preserve_the_old_segment() {
    let old = Arc::new(Dictionary::from_tsv("jia'nan\t甲南\t5\njia'nan\t佳南\t1\n").unwrap());
    let reordered = Arc::new(Dictionary::from_tsv("jia'nan\t甲南\t1\njia'nan\t佳南\t5\n").unwrap());
    let new = Arc::new(Dictionary::from_tsv("jian'an\t甲南\t1\njia'nan\t佳南\t5\n").unwrap());
    let corpus = ["jiananx".to_owned()];
    for mode in [false, true] {
        assert_eq!(compare(&corpus, &old, &reordered, mode, 0, "no-rules").2, 0);
        let (_, details, lost) = compare(&corpus, &old, &new, mode, 0, "no-rules");
        assert_eq!(lost, 1);
        assert!(details.contains("\t甲南\tjia'nan\t6\t"));
        assert!(details.contains("佳南|jia'nan|6"));
        assert!(details.contains("甲南|jian'an|6"));
    }
}
