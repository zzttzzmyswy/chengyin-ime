// SPDX-License-Identifier: GPL-3.0-or-later
use chengyin_core::*;
use std::sync::Arc;
fn press(s: &mut Session, k: Key) {
    assert!(s.process(k, Modifiers::default()).handled);
}
fn input(s: &mut Session, text: &str) {
    for c in text.chars() {
        let r = s.process(Key::Character(c), Modifiers::default());
        assert!(r.handled && !r.limited, "{text} / {c}");
    }
}
fn page_words(s: &Session) -> Vec<String> {
    (0..s.candidate_count())
        .map(|i| s.candidate(i).unwrap().text.to_owned())
        .collect()
}

fn first_page_segment(s: &Session, word: &str, consumed: usize) -> usize {
    (0..s.candidate_count())
        .find(|&i| {
            s.candidate(i).unwrap().text == word && s.candidate_consumed(i) == Some(consumed)
        })
        .unwrap_or_else(|| {
            panic!(
                "{}: {word}/{consumed} missing from {:?}",
                s.preedit(),
                page_words(s)
            )
        })
}

#[test]
fn current_payment_device_and_travel_terms_commit_the_full_input() {
    let dictionary =
        Arc::new(Dictionary::from_binary(include_bytes!("../../../data/daily.mswydict")).unwrap());
    // Ranks are one-based. Preserve established readings for ambiguous inputs
    // and verify the selected target consumes even explicitly separated input.
    let cases = [
        ("mian'mi", "绵密", 1),
        ("mian'mi", "免密", 2),
        ("shou'kuan'ma", "收款码", 1),
        ("tou'ping", "投屏", 1),
        ("xian'shang'hui'yi", "线上会议", 1),
        ("chong'dian'zhuang", "充电桩", 1),
        ("dian'zi'deng'ji'pai", "电子登机牌", 1),
        ("suo'ping", "锁屏", 1),
        ("du'ping", "读屏", 1),
        ("yu'yin'zhuan'xie", "语音转写", 1),
        ("gao'dui'bi'du", "高对比度", 1),
        ("mian'mi'zhi'fu", "免密支付", 1),
        ("fu'kuan'ma", "付款码", 1),
        ("cheng'che'ma", "乘车码", 1),
        ("wu'xian'tou'ping", "无线投屏", 1),
        ("ping'mu'yue'du'qi", "屏幕阅读器", 1),
        ("shi'shi'zi'mu", "实时字幕", 1),
        ("hui'yi'lian'jie", "会议链接", 1),
        ("chong'dian'zhan", "充电站", 1),
        ("deng'ji'pai", "登机牌", 1),
        ("suo'ping'mi'ma", "锁屏密码", 1),
        ("dian'shang", "点上", 1),
        ("dian'shang", "殿上", 2),
        ("dian'shang", "电商", 3),
        ("huan'cheng", "换成", 1),
        ("huan'cheng", "换乘", 2),
    ];
    for incremental in [false, true] {
        for flags in [0, fuzzy::OPTIONS_MASK] {
            for (canonical, wanted, rank) in cases {
                let compact = canonical.replace('\'', "");
                for typed in [compact.as_str(), canonical] {
                    let mut s = Session::new(Arc::clone(&dictionary));
                    assert!(s.configure_incremental(incremental) && s.configure_matching(flags));
                    input(&mut s, typed);
                    let row = rank - 1;
                    assert_eq!(s.candidate(row).map(|c| c.text), Some(wanted), "{typed}");
                    assert_eq!(s.candidate_consumed(row), Some(typed.len()), "{typed}");
                    press(&mut s, Key::Select(row));
                    assert_eq!(s.commit(), wanted, "{typed}");
                    assert!(s.preedit().is_empty());
                }
            }
        }
    }
}

#[test]
fn modern_daily_words_are_visible_in_all_four_input_configurations() {
    let dictionary =
        Arc::new(Dictionary::from_binary(include_bytes!("../../../data/daily.mswydict")).unwrap());
    for incremental in [false, true] {
        for flags in [0, fuzzy::OPTIONS_MASK] {
            for (typed, wanted) in [
                ("weixin", "微信"),
                ("wangyueche", "网约车"),
                ("gongxiangdanche", "共享单车"),
                ("kuaidigui", "快递柜"),
                ("yunwendang", "云文档"),
                ("renlianshibie", "人脸识别"),
                ("shuangyinsurenzheng", "双因素认证"),
                ("jiankangma", "健康码"),
            ] {
                let mut s = Session::new(Arc::clone(&dictionary));
                assert!(s.configure_incremental(incremental));
                assert!(s.configure_matching(flags));
                input(&mut s, typed);
                let words = page_words(&s);
                assert!(
                    words.iter().any(|word| word == wanted),
                    "{typed}: {words:?}"
                );
                if typed == "weixin" {
                    assert_eq!(&words[..5], ["微信", "威信", "违心", "维新", "唯心"]);
                    assert_eq!(s.candidate_consumed(0), Some(typed.len()));
                    press(&mut s, Key::Space);
                    assert_eq!(s.commit(), wanted);
                }
            }
        }
    }
}

#[test]
fn full_pinyin_offers_modern_phrases_and_composes_reusable_words() {
    let d =
        Arc::new(Dictionary::from_binary(include_bytes!("../../../data/daily.mswydict")).unwrap());
    for incremental in [false, true] {
        for flags in [0, fuzzy::OPTIONS_MASK] {
            for (pinyin, expected, first, composed) in [
                (
                    "geng'gai'shou'huo'di'zhi",
                    "更改收货地址",
                    "更改收货地址",
                    true,
                ),
                (
                    "tian'xie'shou'huo'di'zhi",
                    "填写收货地址",
                    "填写收货地址",
                    true,
                ),
                (
                    "que'ren'shou'huo'di'zhi",
                    "确认收货地址",
                    "确认收货地址",
                    true,
                ),
                ("chuang'kou'qu'yao", "窗口取药", "窗口取药", true),
                ("qu'yao'chuang'kou", "取药窗口", "取药窗口", true),
                ("qu'bing'shao'tang", "去冰少糖", "去冰少糖", true),
                ("shang'men'qu'jian", "上门取件", "上门取件", false),
                ("zhou'mo'you'yue", "周末有约", "周末有约", false),
                ("you'yue", "有约", "优越", false),
                ("shi'cai", "食材", "石材", false),
                ("jie'shu'zheng", "借书证", "借书证", false),
                ("huan'shu'ri'qi", "还书日期", "还书日期", true),
                ("yan'yuan'lu'fan'hui", "沿原路返回", "沿原路返回", true),
                ("dai'shang'yu'yi", "带上雨衣", "带上雨衣", true),
                ("feng'shang'niu'kou", "缝上纽扣", "缝上纽扣", true),
                ("dan'du'qing'xi", "单独清洗", "单独清洗", true),
                ("jie'pai'qi", "节拍器", "节拍器", false),
                ("man'su'lian'xi", "慢速练习", "慢速练习", true),
                ("cong'fu'ge'kai'shi", "从副歌开始", "从副歌开始", true),
                ("bu'quan'cai'liao", "补全材料", "补全材料", true),
                ("yong'mao", "泳帽", "泳帽", true),
                ("dai'hao'yong'mao", "戴好泳帽", "戴好泳帽", true),
                ("ti'jiao'zuo'ye", "提交作业", "提交作业", true),
                ("kao'shi'zuo'wei", "考试座位", "考试座位", true),
                ("song'yi'song'tu", "松一松土", "松一松土", true),
                ("fen'kai'qing'xi", "分开清洗", "分开清洗", true),
                ("fen'duan'lian'xi", "分段练习", "分段练习", true),
                ("dai'shang'yu'san", "带上雨伞", "带上雨伞", true),
                ("feng'shang'bu'ding", "缝上补丁", "缝上补丁", true),
                ("bu'quan'xin'xi", "补全信息", "补全信息", true),
                ("qing'xi", "清洗", "清晰", false),
                ("lian'xi", "练习", "联系", false),
                ("zuo'wei", "座位", "作为", false),
                ("yu'yi", "雨衣", "予以", false),
            ] {
                let compact = pinyin.replace('\'', "");
                for typed in [compact.as_str(), pinyin] {
                    let mut s = Session::new(Arc::clone(&d));
                    assert!(s.configure_incremental(incremental) && s.configure_matching(flags));
                    input(&mut s, typed);
                    assert_eq!(
                        s.candidate(0).unwrap().text,
                        first,
                        "{typed}/{incremental}/{flags}"
                    );
                    let row = first_page_segment(&s, expected, typed.len());
                    if composed {
                        assert_eq!(
                            s.candidate(row).unwrap().frequency,
                            0,
                            "{typed} must compose existing words"
                        );
                    }
                    press(&mut s, Key::Select(row));
                    assert_eq!(s.commit(), expected);
                    assert!(s.preedit().is_empty());
                }
            }
        }
    }
}

#[test]
fn select_an_exact_segment_after_typing_the_whole_phrase() {
    let d =
        Arc::new(Dictionary::from_binary(include_bytes!("../../../data/daily.mswydict")).unwrap());
    for incremental in [false, true] {
        for flags in [0, fuzzy::OPTIONS_MASK] {
            for (leading, tail, prefix, suffix, suffix_rank) in [
                ("genggai", "shouhuodizhi", "更改", "收货地址", Some(0)),
                ("geng'gai'", "shou'huo'di'zhi", "更改", "收货地址", Some(0)),
                // Context can promote 有约 after 周末. A fresh youyue session is
                // checked separately above to preserve the usual reading 优越.
                ("zhoumo", "youyue", "周末", "有约", None),
                ("dandu", "qingxi", "单独", "清洗", None),
                ("dan'du'", "qing'xi", "单独", "清洗", None),
                ("mansu", "lianxi", "慢速", "练习", None),
                ("buquan", "cailiao", "补全", "材料", Some(0)),
                ("daihao", "yongmao", "戴好", "泳帽", None),
            ] {
                let raw = format!("{leading}{tail}");
                let whole = format!("{prefix}{suffix}");
                let mut s = Session::new(Arc::clone(&d));
                assert!(s.configure(9, true, false));
                assert!(s.configure_incremental(incremental) && s.configure_matching(flags));
                input(&mut s, &raw);
                let row = first_page_segment(&s, prefix, leading.len());
                press(&mut s, Key::Select(row));
                assert_eq!(s.profile().entry_count(), 0);
                if incremental {
                    assert_eq!((s.commit(), s.preedit()), (prefix, tail));
                    assert_eq!(s.learning_key(), leading.trim_end_matches('\''));
                } else {
                    assert_eq!(s.commit(), "");
                    assert_eq!(s.preedit(), format!("{prefix}{tail}"));
                    assert!(s.learning_key().is_empty());
                }
                assert_eq!(s.learn_commit(), incremental);
                assert!(!s.learn_commit());
                let row = first_page_segment(&s, suffix, tail.len());
                if let Some(expected) = suffix_rank {
                    assert_eq!(row, expected);
                }
                press(&mut s, Key::Select(row));
                assert!(s.preedit().is_empty());
                if incremental {
                    assert_eq!((s.commit(), s.learning_key()), (suffix, tail));
                    assert_eq!(s.learning_phrase(), Some((raw.as_str(), whole.as_str())));
                    assert_eq!(s.profile().entry_count(), 1);
                } else {
                    assert_eq!(
                        (s.commit(), s.learning_key()),
                        (whole.as_str(), raw.as_str())
                    );
                    assert_eq!(s.learning_phrase(), None);
                    assert_eq!(s.profile().entry_count(), 0);
                }
                assert!(s.learn_commit());
                assert!(!s.learn_commit());
                assert_eq!(s.profile().entry_count(), if incremental { 3 } else { 1 });
                assert!(!s.process(Key::Space, Modifiers::default()).handled);
                assert!(s.commit().is_empty());
            }
        }
    }
}

#[test]
fn distant_partial_syllables_do_not_crowd_an_exact_place_name_off_the_first_page() {
    let d =
        Arc::new(Dictionary::from_binary(include_bytes!("../../../data/daily.mswydict")).unwrap());
    // Four keystroke snapshots previously filled the page with expanded sentences
    // and displaced the exact place name already fully spelled at the beginning.
    for incremental in [false, true] {
        for flags in [0, fuzzy::OPTIONS_MASK] {
            for ending in ["y", "yund", "yundo", "yundon"] {
                let tail = format!("yantangcungansunazhusheye{ending}");
                let mut s = Session::new(Arc::clone(&d));
                assert!(s.configure_incremental(incremental) && s.configure_matching(flags));
                for c in format!("yibin{tail}").chars() {
                    press(&mut s, Key::Character(c));
                }
                let row = first_page_segment(&s, "宜宾", 5);
                press(&mut s, Key::Select(row));
                if incremental {
                    assert_eq!((s.commit(), s.preedit()), ("宜宾", tail.as_str()));
                } else {
                    assert_eq!(s.commit(), "");
                    assert_eq!(s.preedit(), format!("宜宾{tail}"));
                }
            }
        }
    }
}

#[test]
fn exhausted_prefix_lookup_cannot_offer_a_different_reading_for_the_whole_suffix() {
    let d =
        Arc::new(Dictionary::from_binary(include_bytes!("../../../data/daily.mswydict")).unwrap());
    let mut s = Session::new(d);
    input(&mut s, "weixin");
    press(&mut s, Key::Select(0));
    assert!(s.learn_commit());
    input(&mut s, "huanshuriqi");
    let prefix = first_page_segment(&s, "还书", 7);
    press(&mut s, Key::Select(prefix));
    assert_eq!(s.preedit(), "还书riqi");
    assert_eq!(s.candidate(0).unwrap().text, "日期");
    while s.has_next_page() {
        assert!(!page_words(&s).iter().any(|word| word == "日子"));
        press(&mut s, Key::PageDown);
    }
    assert!(!page_words(&s).iter().any(|word| word == "日子"));
    while s.page() > 0 {
        press(&mut s, Key::PageUp);
    }
    press(&mut s, Key::Select(0));
    assert_eq!(s.commit(), "还书日期");
}

#[test]
fn nearby_keyboard_corrections_leave_the_exact_tongma_segment_selectable() {
    let d =
        Arc::new(Dictionary::from_binary(include_bytes!("../../../data/daily.mswydict")).unwrap());
    let mut s = Session::new(d);
    assert!(s.configure_incremental(true) && s.configure_matching(fuzzy::OPTIONS_MASK));
    input(&mut s, "tongmai");
    let row = first_page_segment(&s, "痛骂", 6);
    press(&mut s, Key::Select(row));
    assert_eq!((s.commit(), s.preedit()), ("痛骂", "i"));
}

#[test]
fn partial_production_management_stays_ahead_of_a_distant_rock_reading() {
    let dictionary =
        Dictionary::from_binary(include_bytes!("../../../data/daily.mswydict")).unwrap();
    let mut session = Session::new(Arc::new(dictionary));
    assert!(session.configure_incremental(true));
    assert!(session.configure_matching(fuzzy::OPTIONS_MASK));
    input(&mut session, "shengchanguan");
    assert_eq!(session.candidate(0).unwrap().text, "生产管理");
}

#[test]
fn all_homophones_page_forward_backward_and_select_once() {
    let mut tsv = String::new();
    for i in 0..137 {
        tsv.push_str(&format!("shi\t候选{i:03}\t{}\n", 1000 - i));
    }
    let mut s = Session::new(Arc::new(Dictionary::from_tsv(&tsv).unwrap()));
    input(&mut s, "shi");
    let mut actual = Vec::new();
    loop {
        actual.extend(page_words(&s));
        if !s.has_next_page() {
            break;
        }
        press(&mut s, Key::PageDown);
    }
    assert_eq!(
        actual,
        (0..137).map(|i| format!("候选{i:03}")).collect::<Vec<_>>()
    );
    assert_eq!(s.page(), 15);
    assert_eq!(s.candidate_count(), 2);
    press(&mut s, Key::PageUp);
    assert_eq!(s.page(), 14);
    assert_eq!(s.candidate(0).unwrap().text, "候选126");
    press(&mut s, Key::Select(5));
    assert_eq!(s.commit(), "候选131");
    assert!(s.preedit().is_empty());
    assert!(!s.process(Key::Space, Modifiers::default()).handled);
    assert!(s.commit().is_empty());
}
#[test]
fn resumable_cursor_matches_scan_for_all_pronunciations_and_completions() {
    let mut tsv = String::new();
    let mut expected = Vec::new();
    for i in 0..100 {
        let key = if i % 2 == 0 { "xi'an" } else { "xian" };
        let text = format!("字{i:03}");
        tsv.push_str(&format!("{key}\t{text}\t{}\n", i + 1));
        expected.push((100 - i, text));
    }
    tsv.push_str("xi'an'ren\t西安人\t9999\n");
    let d = Dictionary::from_tsv(&tsv).unwrap();
    let mut cursor = CandidateCursor::new();
    cursor.reset(&d, "xian").unwrap();
    // Cursor deliberately exposes IDs; lookup/session handle equal-text dedup.
    // Compare observable pages independently to exact-first frequency ordering.
    let mut s = Session::new(Arc::new(d));
    input(&mut s, "xian");
    let mut words = Vec::new();
    loop {
        words.extend(page_words(&s));
        if !s.has_next_page() {
            break;
        }
        press(&mut s, Key::PageDown);
    }
    expected.sort();
    let mut wanted: Vec<_> = expected.into_iter().map(|e| e.1).collect();
    wanted.push("西安人".into());
    assert_eq!(words, wanted);
}
#[test]
fn sentence_selection_segmentation_and_unlock_are_lossless() {
    let d = Arc::new(
        Dictionary::from_tsv("wo\t我\t100\nxi'huan\t喜欢\t50\nni\t你\t100\nni\t尼\t2\n").unwrap(),
    );
    let mut s = Session::new(d);
    input(&mut s, "woxihuanni");
    assert_eq!(s.candidate(0).unwrap().text, "我喜欢你");
    press(&mut s, Key::Space);
    assert_eq!(s.commit(), "我喜欢你");
    input(&mut s, "woxihuanni");
    let segment = (0..s.candidate_count())
        .find(|&i| s.candidate(i).unwrap().text == "我" && s.candidate_consumed(i) == Some(2))
        .unwrap();
    press(&mut s, Key::Select(segment));
    assert_eq!(s.preedit(), "我xihuanni");
    assert!(s.commit().is_empty());
    press(&mut s, Key::Home);
    assert_eq!(s.preedit_cursor(), 3);
    press(&mut s, Key::Backspace);
    assert_eq!(s.preedit(), "woxihuanni");
    assert_eq!(s.preedit_cursor(), 2);
    press(&mut s, Key::End);
    press(&mut s, Key::Space);
    assert_eq!(s.commit(), "我喜欢你");
    input(&mut s, "wo'xi'huan'ni");
    assert_eq!(s.candidate(0).unwrap().text, "我喜欢你");
    press(&mut s, Key::Enter);
    assert_eq!(s.commit(), "wo'xi'huan'ni");
}
#[test]
fn caret_insert_delete_and_failed_edit_preserve_correct_position() {
    let mut s = Session::new(demo_dictionary());
    input(&mut s, "nhao");
    press(&mut s, Key::Home);
    press(&mut s, Key::Right);
    press(&mut s, Key::Character('i'));
    assert_eq!(s.preedit(), "nihao");
    assert_eq!(s.preedit_cursor(), 2);
    press(&mut s, Key::Delete);
    assert_eq!(s.preedit(), "niao");
    assert_eq!(s.preedit_cursor(), 2);
    press(&mut s, Key::Character('h'));
    assert_eq!(s.preedit(), "nihao");
    press(&mut s, Key::Home);
    let r = s.process(Key::Character('\''), Modifiers::default());
    assert!(!r.limited);
    assert_eq!(s.preedit(), "nihao");
    assert_eq!(s.preedit_cursor(), 0);
    press(&mut s, Key::End);
    press(&mut s, Key::Space);
    assert_eq!(s.commit(), "你好");
}
#[test]
fn binary_roundtrip_rejects_truncation_damage_and_invalid_structure() {
    let d = Dictionary::from_tsv(include_str!("../../../data/daily.tsv")).unwrap();
    let bytes = d.to_binary();
    assert_eq!(bytes, include_bytes!("../../../data/daily.mswydict"));
    let decoded = Dictionary::from_binary(&bytes).unwrap();
    assert_eq!(decoded.entry_count(), d.entry_count());
    assert_eq!(decoded.to_binary(), bytes);
    for query in ["nihao", "zhongguo", "shuru", "nv'er", "xian", "shi", "ren"] {
        let a = d.lookup(query).unwrap();
        let b = decoded.lookup(query).unwrap();
        assert_eq!(
            (0..a.len())
                .map(|i| a.get(&d, i).unwrap())
                .collect::<Vec<_>>(),
            (0..b.len())
                .map(|i| b.get(&decoded, i).unwrap())
                .collect::<Vec<_>>()
        );
    }
    for n in [0, 1, 8, 35, 36, 100, bytes.len() - 1] {
        assert!(Dictionary::from_binary(&bytes[..n]).is_err());
    }
    for n in [0, 8, 12, 20, 28, 32, 36, bytes.len() - 1] {
        let mut broken = bytes.clone();
        broken[n] ^= 0x80;
        assert!(Dictionary::from_binary(&broken).is_err());
    }
    // Recompute CRC after malicious structural edits: checksum alone is insufficient.
    let mut corrupt = bytes.clone();
    corrupt[36..40].copy_from_slice(&u32::MAX.to_le_bytes());
    let mut crc = !0u32;
    for &b in &corrupt[36..] {
        crc ^= u32::from(b);
        for _ in 0..8 {
            crc = (crc >> 1) ^ if crc & 1 != 0 { 0xedb88320 } else { 0 };
        }
    }
    corrupt[32..36].copy_from_slice(&(!crc).to_le_bytes());
    assert!(Dictionary::from_binary(&corrupt).is_err());
    // A per-entry budget, so the guard keeps its meaning as the lexicon grows:
    // 384 bytes/entry is what the previous fixed 32 MiB bound allowed at 87,540
    // entries.
    assert!(d.estimated_heap_bytes() <= d.entry_count() * 384);
}
#[test]
fn daily_vocabulary_composes_phrases_absent_from_the_source() {
    let d = Arc::new(Dictionary::from_tsv(include_str!("../../../data/daily.tsv")).unwrap());
    let mut s = Session::new(d);
    for (spelling, wanted) in [
        ("woxihuanzhongwen", "我喜欢中文"),
        ("jintiantianqihenhao", "今天天气很好"),
        ("womenmingtianjian", "我们明天见"),
    ] {
        input(&mut s, spelling);
        let first = s.candidate(0).unwrap().text.to_owned();
        assert_eq!(first, wanted, "{spelling}");
        press(&mut s, Key::Space);
        assert_eq!(s.commit(), wanted);
    }
}

#[test]
fn sentence_order_matches_independent_exhaustive_lexical_oracle() {
    let entries = [
        ("a", "阿", 100.0f64),
        ("a", "啊", 10.0),
        ("b", "吧", 70.0),
        ("b", "八", 5.0),
        ("c", "此", 90.0),
        ("c", "次", 20.0),
        ("a'b", "阿吧", 20.0),
        ("b'c", "吧此", 10.0),
    ];
    let source = entries
        .iter()
        .map(|(p, t, f)| format!("{p}\t{t}\t{f}\n"))
        .collect::<String>();
    let total: f64 = entries.iter().map(|e| e.2).sum();
    fn enumerate(
        entries: &[(&str, &str, f64)],
        total: f64,
        remaining: &str,
        prefix: String,
        previous: Option<&str>,
        cost: f64,
        output: &mut Vec<(f64, String)>,
    ) {
        if remaining.is_empty() {
            output.push((cost, prefix));
            return;
        }
        for &(key, text, freq) in entries {
            let plain = key.replace('\'', "");
            if let Some(rest) = remaining.strip_prefix(&plain) {
                if let Some(left) = previous {
                    // Exhaustively check witnesses crossing every boundary that
                    // touches a character. This fixture has no authored frames.
                    if left.chars().count() == 1 || text.chars().count() == 1 {
                        let a: Vec<_> = left.chars().collect();
                        let b: Vec<_> = text.chars().collect();
                        let mut witnessed = false;
                        for i in 1..=a.len().min(3) {
                            for j in 1..=b.len().min(3) {
                                let join: String = a[a.len() - i..].iter().chain(&b[..j]).collect();
                                witnessed |= entries.iter().any(|e| e.1 == join);
                            }
                        }
                        if !witnessed {
                            continue;
                        }
                    }
                }
                enumerate(
                    entries,
                    total,
                    rest,
                    format!("{prefix}{text}"),
                    Some(text),
                    cost + total.ln() - freq.ln() + 1.0,
                    output,
                );
            }
        }
    }
    let mut expected = Vec::new();
    enumerate(
        &entries,
        total,
        "abc",
        String::new(),
        None,
        0.0,
        &mut expected,
    );
    expected.sort_by(|a, b| a.0.total_cmp(&b.0).then(a.1.cmp(&b.1)));
    let mut seen = std::collections::BTreeSet::new();
    expected.retain(|e| seen.insert(e.1.clone()));
    let mut s = Session::new(Arc::new(Dictionary::from_tsv(&source).unwrap()));
    input(&mut s, "abc");
    let mut actual = Vec::new();
    loop {
        for i in 0..s.candidate_count() {
            if s.candidate_consumed(i) == Some(3) {
                actual.push(s.candidate(i).unwrap().text.to_owned());
            }
        }
        if !s.has_next_page() {
            break;
        }
        press(&mut s, Key::PageDown);
    }
    assert_eq!(
        actual,
        expected
            .iter()
            .take(16)
            .map(|e| e.1.clone())
            .collect::<Vec<_>>()
    );
}

#[test]
fn unfinished_last_syllable_and_unknown_tail_keep_all_raw_input() {
    let d = Arc::new(
        Dictionary::from_tsv("wo\t我\t100\nxi'huan\t喜欢\t50\nzhong'wen\t中文\t50\n").unwrap(),
    );
    let mut s = Session::new(d);
    input(&mut s, "woxihuanzhongw");
    assert_eq!(s.candidate(0).unwrap().text, "我喜欢中文");
    press(&mut s, Key::Escape);
    input(&mut s, "wovvvv");
    assert_eq!(s.candidate(0).unwrap().text, "我");
    press(&mut s, Key::Space);
    assert_eq!(s.preedit(), "我vvvv");
    assert!(s.commit().is_empty());
    press(&mut s, Key::Space);
    assert_eq!(s.commit(), "我vvvv");
    assert!(s.preedit().is_empty());
}

#[test]
fn unlocking_cannot_overflow_the_utf8_preedit_contract() {
    let d = Arc::new(
        Dictionary::from_tsv(&format!(
            "aa\t{}\t10\nbbbbbbbbbbbbbbbbbbbb\t中\t10\n",
            "长".repeat(67)
        ))
        .unwrap(),
    );
    let mut s = Session::new(d);
    input(&mut s, "aabbbbbbbbbbbbbbbbbbbbz");
    press(&mut s, Key::Space);
    press(&mut s, Key::Space);
    assert_eq!(s.preedit(), format!("{}中z", "长".repeat(67)));
    input(&mut s, &"v".repeat(40));
    press(&mut s, Key::Home);
    let previous = s.preedit().to_owned();
    let cursor = s.preedit_cursor();
    let result = s.process(Key::Backspace, Modifiers::default());
    assert!(result.handled && result.limited);
    assert_eq!(s.preedit(), previous);
    assert_eq!(s.preedit_cursor(), cursor);
    assert!(s.preedit().len() <= MAX_TEXT_BYTES);
}

/// I05: the shipped lexicon must stay at least twice the I04 size, stay inside the
/// v2 format limits, and actually cover words the previous lexicon lacked.
#[test]
fn shipped_lexicon_is_at_least_double_the_i04_size_and_covers_new_words() {
    let d = Dictionary::from_tsv(include_str!("../../../data/daily.tsv")).unwrap();
    assert!(
        d.entry_count() >= 175_080,
        "lexicon shrank below the I05 target: {}",
        d.entry_count()
    );
    assert!(d.entry_count() < 250_000, "entry limit");
    assert!(d.estimated_heap_bytes() < 64 * 1024 * 1024);
    assert_eq!(
        Dictionary::from_binary(include_bytes!("../../../data/daily.mswydict"))
            .unwrap()
            .entry_count(),
        d.entry_count()
    );
    // Typed letters whose best candidate the I04 lexicon got wrong because it had
    // no entry with that reading. Each now resolves to the real word.
    let d = Arc::new(d);
    for (typed, wanted) in [
        ("alaboyu", "阿拉伯语"),
        ("alishan", "阿里山"),
        ("ajimide", "阿基米德"),
        ("shujukuchaxun", "数据库查询"),
    ] {
        let mut s = Session::new(Arc::clone(&d));
        input(&mut s, typed);
        assert_eq!(s.candidate(0).unwrap().text, wanted, "{typed}");
    }
}
