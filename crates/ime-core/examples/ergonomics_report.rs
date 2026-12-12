// SPDX-License-Identifier: GPL-3.0-or-later
//! Real-world human-computer ergonomics benchmark for Chengyin IME.
//!
//! Measures end-to-end typing effort across common everyday sentences,
//! uncommon/domain phrases, productive grammar constructions, syllable
//! ambiguity & polyphones, fuzzy/typo/mixed/initials, and unseen daily
//! compounds (including `data/eval/modern_holdout_v4.tsv`).
//!
//! Metrics:
//! - top1: exact whole-target hit at candidate slot 1 (ideal: 1 Space key)
//! - top9: exact whole-target hit on page 1 (no paging)
//! - selections: simulated selections required to commit the full target text
//!   (ideal = 1.00; manual segmentation requires 2..N selections)
//! - extra_actions: non-Space scans + page turns + extra segment selections
//!   (ideal = 0.00; lower is better; old/new ratio measures ergonomic speedup)

use chengyin_core::{fuzzy::OPTIONS_MASK, Dictionary, Key, Modifiers, Session};
use std::collections::BTreeMap;
use std::sync::Arc;
use std::time::Instant;

struct Case {
    category: &'static str,
    flags: u32,
    input: &'static str,
    expected: &'static str,
}

const CASES: &[Case] = &[
    // 1. Common everyday sentences (25)
    Case {
        category: "everyday",
        flags: 0,
        input: "jintianzhongwuchishenme",
        expected: "今天中午吃什么",
    },
    Case {
        category: "everyday",
        flags: 0,
        input: "woxiangqubeijinglvyou",
        expected: "我想去北京旅游",
    },
    Case {
        category: "everyday",
        flags: 0,
        input: "nimenshenmeshihouchufa",
        expected: "你们什么时候出发",
    },
    Case {
        category: "everyday",
        flags: 0,
        input: "zhegewentizenmejiejue",
        expected: "这个问题怎么解决",
    },
    Case {
        category: "everyday",
        flags: 0,
        input: "mashangjiudaole",
        expected: "马上就到了",
    },
    Case {
        category: "everyday",
        flags: 0,
        input: "bangwokanxiazhegedaima",
        expected: "帮我看下这个代码",
    },
    Case {
        category: "everyday",
        flags: 0,
        input: "tayinggaiyijinghuijiale",
        expected: "他应该已经回家了",
    },
    Case {
        category: "everyday",
        flags: 0,
        input: "buyaowangjidaishouji",
        expected: "不要忘记带手机",
    },
    Case {
        category: "everyday",
        flags: 0,
        input: "qingwenzheliyoudiantima",
        expected: "请问这里有电梯吗",
    },
    Case {
        category: "everyday",
        flags: 0,
        input: "zhecihuiyigaidaomingtian",
        expected: "这次会议改到明天",
    },
    Case {
        category: "everyday",
        flags: 0,
        input: "womendouhenxihuanzhege",
        expected: "我们都很喜欢这个",
    },
    Case {
        category: "everyday",
        flags: 0,
        input: "tianqiyuelaiyuelengle",
        expected: "天气越来越冷了",
    },
    Case {
        category: "everyday",
        flags: 0,
        input: "mingtianshangwujiudiankaihui",
        expected: "明天上午九点开会",
    },
    Case {
        category: "everyday",
        flags: 0,
        input: "nizuijingongzuomangbumang",
        expected: "你最近工作忙不忙",
    },
    Case {
        category: "everyday",
        flags: 0,
        input: "xiabanyiqichiwanfanba",
        expected: "下班一起吃晚饭吧",
    },
    Case {
        category: "everyday",
        flags: 0,
        input: "zhoumodasuanqunaliwan",
        expected: "周末打算去哪里玩",
    },
    Case {
        category: "everyday",
        flags: 0,
        input: "woxianbawenjianfageini",
        expected: "我先把文件发给你",
    },
    Case {
        category: "everyday",
        flags: 0,
        input: "zhejianshinibuyongdanxin",
        expected: "这件事你不用担心",
    },
    Case {
        category: "everyday",
        flags: 0,
        input: "qingbamenguanyixiaxiexie",
        expected: "请把门关一下谢谢",
    },
    Case {
        category: "everyday",
        flags: 0,
        input: "denghuiwozailianxini",
        expected: "等会我再联系你",
    },
    Case {
        category: "everyday",
        flags: 0,
        input: "shoujikuaimeidianle",
        expected: "手机快没电了",
    },
    Case {
        category: "everyday",
        flags: 0,
        input: "gangcaibuhaoyisimeijiedao",
        expected: "刚才不好意思没接到",
    },
    Case {
        category: "everyday",
        flags: 0,
        input: "yihuizaiditiekoujian",
        expected: "一会在地铁口见",
    },
    Case {
        category: "everyday",
        flags: 0,
        input: "youkongyiqihebeikafei",
        expected: "有空一起喝杯咖啡",
    },
    Case {
        category: "everyday",
        flags: 0,
        input: "xianzaiyijinghenwanle",
        expected: "现在已经很晚了",
    },
    // 2. Uncommon, technical & domain phrases/sentences (25)
    Case {
        category: "domain",
        flags: 0,
        input: "pinyinzhengjupipei",
        expected: "拼音整句匹配",
    },
    Case {
        category: "domain",
        flags: 0,
        input: "shurufasuanfayouhua",
        expected: "输入法算法优化",
    },
    Case {
        category: "domain",
        flags: 0,
        input: "fenbushishiwuyizhixing",
        expected: "分布式事务一致性",
    },
    Case {
        category: "domain",
        flags: 0,
        input: "neicunduiqiyuhuancunmingzhong",
        expected: "内存对齐与缓存命中",
    },
    Case {
        category: "domain",
        flags: 0,
        input: "juanjishenjingwangluotuili",
        expected: "卷积神经网络推理",
    },
    Case {
        category: "domain",
        flags: 0,
        input: "diwenchaodaocailiaoyanjiu",
        expected: "低温超导材料研究",
    },
    Case {
        category: "domain",
        flags: 0,
        input: "weichuangshoushushuhoukangfu",
        expected: "微创手术术后康复",
    },
    Case {
        category: "domain",
        flags: 0,
        input: "zhishichanquanqinquanjiufen",
        expected: "知识产权侵权纠纷",
    },
    Case {
        category: "domain",
        flags: 0,
        input: "gongyingliankucunzhouzhuanlv",
        expected: "供应链库存周转率",
    },
    Case {
        category: "domain",
        flags: 0,
        input: "jiducaiwushenjibaogao",
        expected: "季度财务审计报告",
    },
    Case {
        category: "domain",
        flags: 0,
        input: "guangfufadianbingwangjieru",
        expected: "光伏发电并网接入",
    },
    Case {
        category: "domain",
        flags: 0,
        input: "liangzijisuanjiucuobianma",
        expected: "量子计算纠错编码",
    },
    Case {
        category: "domain",
        flags: 0,
        input: "xinxueguanzaoyingjiancha",
        expected: "心血管造影检查",
    },
    Case {
        category: "domain",
        flags: 0,
        input: "gaopinjiaoyicuoheyinqing",
        expected: "高频交易撮合引擎",
    },
    Case {
        category: "domain",
        flags: 0,
        input: "tanzhonghelvsezhuanxing",
        expected: "碳中和绿色转型",
    },
    Case {
        category: "domain",
        flags: 0,
        input: "xinnengyuanqichereguanli",
        expected: "新能源汽车热管理",
    },
    Case {
        category: "domain",
        flags: 0,
        input: "gongyehulianwangbianyuanjisuan",
        expected: "工业互联网边缘计算",
    },
    Case {
        category: "domain",
        flags: 0,
        input: "kaiyuanxieyijianrongxinghecha",
        expected: "开源协议兼容性核查",
    },
    Case {
        category: "domain",
        flags: 0,
        input: "yibufeizusaiwangluobiancheng",
        expected: "异步非阻塞网络编程",
    },
    Case {
        category: "domain",
        flags: 0,
        input: "cifafenxiyuyufashu",
        expected: "词法分析与语法树",
    },
    Case {
        category: "domain",
        flags: 0,
        input: "yuyinshibieshengxuemoxing",
        expected: "语音识别声学模型",
    },
    Case {
        category: "domain",
        flags: 0,
        input: "wurenjihangpaicehui",
        expected: "无人机航拍测绘",
    },
    Case {
        category: "domain",
        flags: 0,
        input: "shengwujiangjiegaofenzicailiao",
        expected: "生物降解高分子材料",
    },
    Case {
        category: "domain",
        flags: 0,
        input: "weixingdaohangdingweijingdu",
        expected: "卫星导航定位精度",
    },
    Case {
        category: "domain",
        flags: 0,
        input: "shujukuduxiefenli",
        expected: "数据库读写分离",
    },
    // 3. Productive Chinese grammar constructions (25)
    Case {
        category: "grammar",
        flags: 0,
        input: "haobuhaochi",
        expected: "好不好吃",
    },
    Case {
        category: "grammar",
        flags: 0,
        input: "youmeiyoushijian",
        expected: "有没有时间",
    },
    Case {
        category: "grammar",
        flags: 0,
        input: "niqubuqu",
        expected: "你去不去",
    },
    Case {
        category: "grammar",
        flags: 0,
        input: "talaimeilai",
        expected: "他来没来",
    },
    Case {
        category: "grammar",
        flags: 0,
        input: "xingbuxingdetong",
        expected: "行不行得通",
    },
    Case {
        category: "grammar",
        flags: 0,
        input: "zhaobudao",
        expected: "找不到",
    },
    Case {
        category: "grammar",
        flags: 0,
        input: "tingbudong",
        expected: "听不懂",
    },
    Case {
        category: "grammar",
        flags: 0,
        input: "kanbuqing",
        expected: "看不清",
    },
    Case {
        category: "grammar",
        flags: 0,
        input: "maibudaopiao",
        expected: "买不到票",
    },
    Case {
        category: "grammar",
        flags: 0,
        input: "laibujile",
        expected: "来不及了",
    },
    Case {
        category: "grammar",
        flags: 0,
        input: "shuobuqingchu",
        expected: "说不清楚",
    },
    Case {
        category: "grammar",
        flags: 0,
        input: "zuowanle",
        expected: "做完了",
    },
    Case {
        category: "grammar",
        flags: 0,
        input: "chiguole",
        expected: "吃过了",
    },
    Case {
        category: "grammar",
        flags: 0,
        input: "kanwanlezhebenshu",
        expected: "看完了这本书",
    },
    Case {
        category: "grammar",
        flags: 0,
        input: "nazhexingli",
        expected: "拿着行李",
    },
    Case {
        category: "grammar",
        flags: 0,
        input: "guanzhedeng",
        expected: "关着灯",
    },
    Case {
        category: "grammar",
        flags: 0,
        input: "manmandezouguoqu",
        expected: "慢慢地走过去",
    },
    Case {
        category: "grammar",
        flags: 0,
        input: "renzhendejianchayibian",
        expected: "认真地检查一遍",
    },
    Case {
        category: "grammar",
        flags: 0,
        input: "gaoxingdetiaoqilai",
        expected: "高兴得跳起来",
    },
    Case {
        category: "grammar",
        flags: 0,
        input: "xinmaidebijibendiannao",
        expected: "新买的笔记本电脑",
    },
    Case {
        category: "grammar",
        flags: 0,
        input: "yigeduoxiaoshi",
        expected: "一个多小时",
    },
    Case {
        category: "grammar",
        flags: 0,
        input: "lianggepingguo",
        expected: "两个苹果",
    },
    Case {
        category: "grammar",
        flags: 0,
        input: "sanzhimao",
        expected: "三只猫",
    },
    Case {
        category: "grammar",
        flags: 0,
        input: "laiyibeikafei",
        expected: "来一杯咖啡",
    },
    Case {
        category: "grammar",
        flags: 0,
        input: "xieleyipianwenzhang",
        expected: "写了一篇文章",
    },
    // 4. Syllable boundary ambiguity, zero-onset & polyphones (15)
    Case {
        category: "ambiguity",
        flags: 0,
        input: "xianjiaotongdaxue",
        expected: "西安交通大学",
    },
    Case {
        category: "ambiguity",
        flags: 0,
        input: "tiananmenguangchang",
        expected: "天安门广场",
    },
    Case {
        category: "ambiguity",
        flags: 0,
        input: "pinganwushi",
        expected: "平安无事",
    },
    Case {
        category: "ambiguity",
        flags: 0,
        input: "fanganyijingqueding",
        expected: "方案已经确定",
    },
    Case {
        category: "ambiguity",
        flags: 0,
        input: "nver",
        expected: "女儿",
    },
    Case {
        category: "ambiguity",
        flags: 0,
        input: "nverhencongming",
        expected: "女儿很聪明",
    },
    Case {
        category: "ambiguity",
        flags: 0,
        input: "xiaonver",
        expected: "小女儿",
    },
    Case {
        category: "ambiguity",
        flags: 0,
        input: "lveduoziyuan",
        expected: "掠夺资源",
    },
    Case {
        category: "ambiguity",
        flags: 0,
        input: "fanduinvedaidongwu",
        expected: "反对虐待动物",
    },
    Case {
        category: "ambiguity",
        flags: 0,
        input: "doushiziji",
        expected: "都是自己",
    },
    Case {
        category: "ambiguity",
        flags: 0,
        input: "dengdaizhangchao",
        expected: "等待涨潮",
    },
    Case {
        category: "ambiguity",
        flags: 0,
        input: "fenkaicunfang",
        expected: "分开存放",
    },
    Case {
        category: "ambiguity",
        flags: 0,
        input: "guanchaoqu",
        expected: "观潮区",
    },
    Case {
        category: "ambiguity",
        flags: 0,
        input: "jiayichuangbeizi",
        expected: "加一床被子",
    },
    Case {
        category: "ambiguity",
        flags: 0,
        input: "zhaohuanchengtongdao",
        expected: "找换乘通道",
    },
    // 5. Fuzzy, typo, initials, mixed & ü-variants under full matching (15)
    Case {
        category: "fuzzy_typo",
        flags: OPTIONS_MASK,
        input: "jintianzhongwuchishenme",
        expected: "今天中午吃什么",
    },
    Case {
        category: "fuzzy_typo",
        flags: OPTIONS_MASK,
        input: "bangwokanxiazhegedaima",
        expected: "帮我看下这个代码",
    },
    Case {
        category: "fuzzy_typo",
        flags: OPTIONS_MASK,
        input: "xianzaikaishiba",
        expected: "现在开始吧",
    },
    Case {
        category: "fuzzy_typo",
        flags: OPTIONS_MASK,
        input: "zhengzebiaodahsi",
        expected: "正则表达式",
    },
    Case {
        category: "fuzzy_typo",
        flags: OPTIONS_MASK,
        input: "zengzebiaodasi",
        expected: "正则表达式",
    },
    Case {
        category: "fuzzy_typo",
        flags: OPTIONS_MASK,
        input: "nizhnaghao",
        expected: "你账号",
    },
    Case {
        category: "fuzzy_typo",
        flags: OPTIONS_MASK,
        input: "wxhzw",
        expected: "我喜欢中文",
    },
    Case {
        category: "fuzzy_typo",
        flags: OPTIONS_MASK,
        input: "zgrm",
        expected: "中国人民",
    },
    Case {
        category: "fuzzy_typo",
        flags: OPTIONS_MASK,
        input: "ssdd",
        expected: "世世代代",
    },
    Case {
        category: "fuzzy_typo",
        flags: OPTIONS_MASK,
        input: "zhongg",
        expected: "中国",
    },
    Case {
        category: "fuzzy_typo",
        flags: OPTIONS_MASK,
        input: "jveding",
        expected: "决定",
    },
    Case {
        category: "fuzzy_typo",
        flags: OPTIONS_MASK,
        input: "qveding",
        expected: "确定",
    },
    Case {
        category: "fuzzy_typo",
        flags: OPTIONS_MASK,
        input: "xvexi",
        expected: "学习",
    },
    Case {
        category: "fuzzy_typo",
        flags: OPTIONS_MASK,
        input: "nvedai",
        expected: "虐待",
    },
    Case {
        category: "fuzzy_typo",
        flags: OPTIONS_MASK,
        input: "nver",
        expected: "女儿",
    },
];

#[derive(Default)]
struct Metrics {
    n: usize,
    top1: usize,
    top9: usize,
    selections: usize,
    extra_actions: usize,
    completed: usize,
    total_ns: u128,
    keystrokes: usize,
}

struct Sample {
    top1: bool,
    top9: bool,
    sels: usize,
    extra: usize,
    done: bool,
    ns: u128,
    keys: usize,
    first: String,
}

impl Metrics {
    fn add(&mut self, s: &Sample) {
        self.n += 1;
        self.top1 += usize::from(s.top1);
        self.top9 += usize::from(s.top9);
        self.selections += s.sels;
        self.extra_actions += s.extra;
        self.completed += usize::from(s.done);
        self.total_ns += s.ns;
        self.keystrokes += s.keys;
    }
    fn line(&self, label: &str) -> String {
        let f = self.n.max(1) as f64;
        format!(
            "{label:<18} n={:<3} top1={:>5.1}%  top9={:>5.1}%  done={:>5.1}%  sels={:>4.2}  extra={:>4.2}  avg_key={:>6.1}us",
            self.n,
            100.0 * self.top1 as f64 / f,
            100.0 * self.top9 as f64 / f,
            100.0 * self.completed as f64 / f,
            self.selections as f64 / f,
            self.extra_actions as f64 / f,
            self.total_ns as f64 / self.keystrokes.max(1) as f64 / 1000.0,
        )
    }
}

/// Simulate a real user typing `input` in incremental mode and completing `expected`.
fn simulate(dictionary: &Arc<Dictionary>, input: &str, expected: &str, flags: u32) -> Sample {
    let mut s = Session::new(Arc::clone(dictionary));
    s.configure(9, true, false);
    s.configure_incremental(true);
    s.configure_matching(flags);

    let start = Instant::now();
    for c in input.chars() {
        s.process(Key::Character(c), Modifiers::default());
    }
    let elapsed = start.elapsed().as_nanos();

    let first = s
        .candidate(0)
        .map(|c| c.text.to_owned())
        .unwrap_or_default();
    let top1 = first == expected;
    let top9 = (0..s.candidate_count()).any(|i| s.candidate(i).unwrap().text == expected);

    // Real-user completion simulation (up to 10 pages per segment)
    let mut remaining = expected;
    let mut selections = 0usize;
    let mut extra_actions = 0usize;
    let mut steps = 0usize;

    while !remaining.is_empty() && !s.preedit().is_empty() && steps < 32 {
        steps += 1;
        // Search up to 8 pages for the longest exact prefix of `remaining`.
        // Prefer whole-remaining match even on a later page over splitting only
        // if within 3 pages; otherwise pick longest prefix on page 0..=8.
        let mut best: Option<(usize, usize, usize)> = None; // (matched_bytes, page, slot)
        let mut page = 0usize;
        loop {
            for i in 0..s.candidate_count() {
                let text = s.candidate(i).unwrap().text;
                if !text.is_empty() && remaining.starts_with(text) {
                    let bytes = text.len();
                    let better = match best {
                        None => true,
                        Some((best_bytes, best_page, _)) => {
                            if bytes == remaining.len() && best_bytes < remaining.len() && page <= 3
                            {
                                true
                            } else if best_bytes == remaining.len() {
                                false
                            } else if page == 0 && best_page > 0 {
                                true
                            } else if page == best_page {
                                bytes > best_bytes
                            } else {
                                bytes > best_bytes && page <= 2
                            }
                        }
                    };
                    if better {
                        best = Some((bytes, page, i));
                    }
                }
            }
            if best.is_some_and(|(b, p, _)| b == remaining.len() && p == 0) {
                break;
            }
            if !s.has_next_page() || page >= 8 {
                break;
            }
            s.process(Key::PageDown, Modifiers::default());
            page += 1;
        }

        let Some((matched_bytes, target_page, slot)) = best else {
            // Could not find any matching prefix -> user must abandon & retype
            extra_actions += remaining.chars().count() * 2;
            return Sample {
                top1,
                top9,
                sels: selections + remaining.chars().count(),
                extra: extra_actions,
                done: false,
                ns: elapsed,
                keys: input.len(),
                first,
            };
        };

        // Rewind to target_page
        while s.page() > target_page {
            s.process(Key::PageUp, Modifiers::default());
        }
        while s.page() < target_page {
            s.process(Key::PageDown, Modifiers::default());
        }
        selections += 1;
        // Extra actions: page turns + non-top1 selection + (extra segment beyond 1)
        extra_actions += target_page + usize::from(slot > 0) + usize::from(selections > 1);
        s.process(Key::Select(slot), Modifiers::default());
        s.learn_commit();
        remaining = &remaining[matched_bytes..];
    }

    let done = remaining.is_empty() && s.preedit().is_empty();
    if !done {
        extra_actions += remaining.chars().count().max(1) * 2;
    }
    Sample {
        top1,
        top9,
        sels: selections,
        extra: extra_actions,
        done,
        ns: elapsed,
        keys: input.len(),
        first,
    }
}

fn eval_tsv(dictionary: &Arc<Dictionary>, path: &str, verbose: bool) {
    let source = std::fs::read_to_string(path).expect("read tsv");
    let mut overall = Metrics::default();
    let mut long_only = Metrics::default();
    for line in source.lines() {
        if line.is_empty() || line.starts_with('#') {
            continue;
        }
        let cols: Vec<&str> = line.split('\t').collect();
        let flags: u32 = cols[2].parse().unwrap();
        let input = cols[3];
        let expected = cols[4];
        let sample = simulate(dictionary, input, expected, flags);
        overall.add(&sample);
        if expected.chars().count() >= 3 {
            long_only.add(&sample);
        }
        if verbose && !sample.top1 {
            println!(
                "  MISS {input:<22} exp={expected:<10} got={:<10} t9={} sels={} extra={}",
                sample.first, sample.top9, sample.sels, sample.extra
            );
        }
    }
    println!("{}", overall.line(&format!("tsv:{path}")));
    println!("{}", long_only.line("  >=3 chars"));
}

fn main() {
    let verbose = std::env::args().any(|a| a == "--verbose");
    let dict =
        Arc::new(Dictionary::from_binary(include_bytes!("../../../data/daily.mswydict")).unwrap());

    println!("=== Real-World Ergonomics Suite (105 items) ===");
    let mut by_cat: BTreeMap<&str, Metrics> = BTreeMap::new();
    let mut total = Metrics::default();
    for case in CASES {
        let sample = simulate(&dict, case.input, case.expected, case.flags);
        by_cat.entry(case.category).or_default().add(&sample);
        total.add(&sample);
        if verbose && !sample.top1 {
            println!(
                "  [{}] {:<28} exp={:<14} got={:<14} t9={} sels={} extra={}",
                case.category,
                case.input,
                case.expected,
                sample.first,
                sample.top9,
                sample.sels,
                sample.extra
            );
        }
    }
    for (cat, m) in &by_cat {
        println!("{}", m.line(cat));
    }
    println!("{}", total.line("OVERALL (105)"));

    println!("\n=== Frozen Independent Holdout v4 (48 items) ===");
    eval_tsv(&dict, "data/eval/modern_holdout_v4.tsv", verbose);
}
