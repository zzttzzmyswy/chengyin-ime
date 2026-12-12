// SPDX-License-Identifier: GPL-3.0-or-later
//! Regression tests for matching accuracy, grammatical sentence decoding,
//! polyphone boundary verification, zero-onset split suppression, and
//! abbreviated/mid-syllable ergonomics.

use chengyin_core::fuzzy::{NEIGHBOR, OPTIONS_MASK};
use chengyin_core::{Dictionary, Key, Modifiers, Session};
use std::sync::{Arc, OnceLock};

fn dictionary() -> Arc<Dictionary> {
    static DICT: OnceLock<Arc<Dictionary>> = OnceLock::new();
    Arc::clone(DICT.get_or_init(|| {
        Arc::new(Dictionary::from_binary(include_bytes!("../../../data/daily.mswydict")).unwrap())
    }))
}

fn new_session(incremental: bool, options: u32) -> Session {
    let mut session = Session::new(dictionary());
    assert!(session.configure(9, true, false));
    assert!(session.configure_matching(options));
    assert!(session.configure_incremental(incremental));
    session
}

fn type_all(session: &mut Session, text: &str) {
    session.reset();
    for c in text.chars() {
        assert!(
            session
                .process(Key::Character(c), Modifiers::default())
                .handled,
            "unhandled key {c:?} in {text:?}"
        );
    }
}

fn first_page(session: &Session) -> Vec<String> {
    (0..session.candidate_count())
        .map(|i| session.candidate(i).unwrap().text.to_owned())
        .collect()
}

#[test]
fn nver_preserves_nv_and_er_instead_of_corrupting_to_nuer() {
    for (incremental, options) in [
        (false, 0),
        (false, OPTIONS_MASK),
        (true, 0),
        (true, OPTIONS_MASK),
    ] {
        let mut session = new_session(incremental, options);
        type_all(&mut session, "nver");
        let words = first_page(&session);
        assert_eq!(
            words.first().map(String::as_str),
            Some("女儿"),
            "inc={incremental} flags={options}: {words:?}"
        );

        type_all(&mut session, "nvren");
        let words = first_page(&session);
        assert_eq!(
            words.first().map(String::as_str),
            Some("女人"),
            "inc={incremental} flags={options}: {words:?}"
        );
    }
}

#[test]
fn multi_word_everyday_and_domain_sentences_reach_top1() {
    let mut session = new_session(true, 0);
    for (input, expected) in [
        ("fanganyijingqueding", "方案已经确定"),
        ("doushiziji", "都是自己"),
        ("zhecihuiyigaidaomingtian", "这次会议改到明天"),
        ("bangwokanxiazhegedaima", "帮我看下这个代码"),
        ("shoujikuaimeidianle", "手机快没电了"),
        ("xianjiaotongdaxue", "西安交通大学"),
        ("yuyinshibieshengxuemoxing", "语音识别声学模型"),
        ("shengwujiangjiegaofenzicailiao", "生物降解高分子材料"),
        ("qiepianzhuangdai", "切片装袋"),
    ] {
        type_all(&mut session, input);
        let words = first_page(&session);
        assert_eq!(
            words.first().map(String::as_str),
            Some(expected),
            "{input}: got {words:?}"
        );
    }
    type_all(&mut session, "jiayichuangbeizi");
    let words = first_page(&session);
    assert!(
        words.iter().any(|w| w == "加一床被子"),
        "jiayichuangbeizi missing 加一床被子 on first page: {words:?}"
    );
}

#[test]
fn grammatical_frames_cover_de_di_de_potential_and_aspect() {
    let mut session = new_session(true, 0);
    for (input, expected) in [
        ("xingbuxingdetong", "行不行得通"),
        ("zhaobudao", "找不到"),
        ("guanzhedeng", "关着灯"),
        ("talaimeilai", "他来没来"),
        ("manmandezouguoqu", "慢慢地走过去"),
        ("gaoxingdetiaoqilai", "高兴得跳起来"),
        ("renzhendejianchayibian", "认真地检查一遍"),
    ] {
        type_all(&mut session, input);
        let words = first_page(&session);
        assert_eq!(
            words.first().map(String::as_str),
            Some(expected),
            "{input}: got {words:?}"
        );
    }
}

#[test]
fn zero_onset_split_is_suppressed_without_apostrophe() {
    let mut session = new_session(true, 0);

    // 2-syllable input must not fabricate a 3-syllable `biao'ji|an` split.
    type_all(&mut session, "biaojian");
    let words = first_page(&session);
    assert!(
        words.first().is_some_and(|w| w.chars().count() == 2),
        "biaojian should prefer 2-char word over zero-onset 3-char split: {words:?}"
    );

    // Unseparated `zhua` must not fabricate a terminal particle split `教主啊`.
    type_all(&mut session, "jianchajiaozhua");
    let words = first_page(&session);
    assert!(
        !words.iter().any(|w| w == "检查教主啊"),
        "jianchajiaozhua must not fabricate terminal zero-onset split: {words:?}"
    );

    // Explicit apostrophe preserves zero-onset syllable separation.
    type_all(&mut session, "xi'an");
    let words = first_page(&session);
    assert_eq!(words.first().map(String::as_str), Some("西安"));
}

#[test]
fn abbreviated_sentences_and_mid_syllable_completions_work_under_all_rules() {
    // Phase 10->11 sentence_index reset keeps abbreviated sentences under OPTIONS_MASK.
    let mut session = new_session(true, OPTIONS_MASK);
    type_all(&mut session, "wxhzw");
    let words = first_page(&session);
    assert!(
        words.iter().any(|w| w == "我喜欢中文"),
        "wxhzw missing 我喜欢中文 under OPTIONS_MASK: {words:?}"
    );

    // Mid-syllable high-frequency current-syllable completion beats OMIT typo noise.
    for options in [0, OPTIONS_MASK] {
        let mut session = new_session(true, options);
        type_all(&mut session, "zhongg");
        let words = first_page(&session);
        assert_eq!(
            words.first().map(String::as_str),
            Some("中国"),
            "zhongg flags={options}: {words:?}"
        );
    }

    // Low-frequency / multi-syllable completions must not displace QWERTY neighbor typos.
    let mut session = new_session(true, NEIGHBOR);
    type_all(&mut session, "chish");
    let words = first_page(&session);
    assert_eq!(
        words.first().map(String::as_str),
        Some("吃素"),
        "chish NEIGHBOR: {words:?}"
    );
}

#[test]
fn installed_host_prefix_slots_remain_stable() {
    for incremental in [false, true] {
        let mut session = new_session(incremental, 0);

        // Windows installed host (`HUANSHURIQI2` -> `还书`, `HUANSHURIQI21` -> `还书日期`)
        // and Fcitx toolkit hosts (`huanshuriqi` key 2 -> `还书riqi`, key 1 -> `还书日期`).
        type_all(&mut session, "huanshuriqi");
        let words = first_page(&session);
        assert_eq!(
            words.first().map(String::as_str),
            Some("还书日期"),
            "inc={incremental}: {words:?}"
        );
        assert_eq!(
            words.get(1).map(String::as_str),
            Some("还书"),
            "inc={incremental}: {words:?}"
        );
        assert!(
            session
                .process(Key::Select(1), Modifiers::default())
                .handled
        );
        if incremental {
            assert_eq!(session.commit(), "还书");
            assert_eq!(session.preedit(), "riqi");
        } else {
            assert_eq!(session.preedit(), "还书riqi");
        }
        assert!(
            session
                .process(Key::Select(0), Modifiers::default())
                .handled
        );
        assert_eq!(
            session.commit(),
            if incremental {
                "日期"
            } else {
                "还书日期"
            },
            "inc={incremental}"
        );

        type_all(&mut session, "genggaishouhuodizhi");
        let words = first_page(&session);
        assert_eq!(
            words.get(1).map(String::as_str),
            Some("更改"),
            "inc={incremental}: {words:?}"
        );

        type_all(&mut session, "danduqingxi");
        let words = first_page(&session);
        assert_eq!(
            words.first().map(String::as_str),
            Some("单独清洗"),
            "inc={incremental}: {words:?}"
        );
    }
}

#[test]
fn synthetic_multi_syllable_single_char_fuzzy_rules_work() {
    let dict = Arc::new(Dictionary::from_tsv("ian'pai\t壬\t900\nuan'pai\t癸\t900\n").unwrap());
    for (flags, input, expected) in [(1u32 << 9, "iangpai", "壬"), (1u32 << 10, "uangpai", "癸")]
    {
        let mut session = Session::new(Arc::clone(&dict));
        assert!(session.configure(9, true, false));
        assert!(session.configure_matching(flags));
        type_all(&mut session, input);
        let words = first_page(&session);
        assert!(
            words.iter().any(|w| w == expected),
            "{input} flags={flags}: missing {expected} in {words:?}"
        );
    }
}
