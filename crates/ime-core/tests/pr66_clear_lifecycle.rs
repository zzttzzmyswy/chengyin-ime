use chengyin_core::{DeviceId, Profile, SyncExport, SyncState};

struct Replica {
    profile: Profile,
    state: SyncState,
}

impl Replica {
    fn new(tag: u8) -> Self {
        let mut id = *b"review-device-00";
        id[15] = tag;
        Self {
            profile: Profile::default(),
            state: SyncState::new(DeviceId::from_bytes(id)),
        }
    }
    fn learn(&mut self, key: &str, text: &str) {
        assert!(self.profile.record_selection(key, text, 0));
    }
    fn snapshot(&self) -> Vec<u8> {
        self.profile.export_sync(&self.state).encode()
    }
    fn receive(&mut self, bytes: &[u8]) {
        self.state
            .merge(&mut self.profile, &SyncExport::decode(bytes).unwrap())
            .unwrap();
    }
    fn count(&self, key: &str, text: &str) -> u32 {
        self.profile.row_state(key, text).map_or(0, |row| row.0)
    }
    fn restart(&mut self) {
        self.profile = Profile::from_binary(&self.profile.to_binary()).unwrap();
        self.state = SyncState::decode(&self.state.encode()).unwrap();
    }
}

fn common_word() -> (Replica, Replica) {
    let (mut a, mut b) = (Replica::new(b'A'), Replica::new(b'B'));
    b.learn("shi", "是");
    a.receive(&b.snapshot());
    b.receive(&a.snapshot());
    assert_eq!((a.count("shi", "是"), b.count("shi", "是")), (1, 1));
    (a, b)
}

#[test]
fn offline_increment_of_an_already_shared_word_survives_clear() {
    let (mut a, mut b) = common_word();
    b.learn("shi", "是");
    a.state.clear(&mut a.profile);
    b.receive(&a.snapshot());
    a.receive(&b.snapshot());
    assert_eq!((a.count("shi", "是"), b.count("shi", "是")), (1, 1));
}

#[test]
fn retrying_the_same_clear_after_relearning_keeps_the_new_confirmation() {
    let (mut a, mut b) = common_word();
    a.state.clear(&mut a.profile);
    let clear = a.snapshot();
    b.receive(&clear);
    assert_eq!(b.count("shi", "是"), 0);
    b.learn("shi", "是");
    b.restart();
    b.receive(&clear);
    assert_eq!(b.count("shi", "是"), 1);
}

#[test]
fn reconnect_finishes_an_offline_clear_without_erasing_new_local_work() {
    let (mut a, mut b) = common_word();
    b.learn("nihao", "你好");
    let on_server = b.snapshot();
    a.state.clear(&mut a.profile);
    a.restart();
    a.learn("xuexi", "学习");
    // Only now can the clearing device read the previously published remote snapshot. This is
    // the *same* clear being completed, not a second one, so it widens the boundary it already
    // issued instead of clearing again — which would also swallow the word learnt just above.
    let published = SyncExport::decode(&on_server).unwrap();
    a.state.extend_clear(&mut a.profile, &published.rows);
    b.receive(&a.snapshot());
    a.receive(&b.snapshot());
    assert_eq!((a.count("nihao", "你好"), b.count("nihao", "你好")), (0, 0));
    assert_eq!((a.count("xuexi", "学习"), b.count("xuexi", "学习")), (1, 1));
}

/// The card's second case in full, including the third replica: the surviving confirmation is one
/// device's, it crosses to the clearing device exactly once, and a replica that meets the pair
/// later agrees with both.
#[test]
fn the_surviving_confirmation_reaches_every_replica_exactly_once() {
    let (mut a, mut b) = common_word();
    b.learn("shi", "是");
    a.state.clear(&mut a.profile);
    let clear = a.snapshot();
    b.receive(&clear);
    // B's own confirmation predates the clear it received, so it is new evidence and stays.
    assert_eq!(b.count("shi", "是"), 1);
    a.receive(&b.snapshot());
    assert_eq!(
        a.count("shi", "是"),
        1,
        "A receives B's one confirmation once"
    );

    // A third device that never saw any of it lands on the same number, and so does a replayed
    // clear afterwards.
    let mut c = Replica::new(b'C');
    c.receive(&a.snapshot());
    c.receive(&b.snapshot());
    assert_eq!(c.count("shi", "是"), 1, "a third replica agrees");
    c.receive(&clear);
    assert_eq!(
        c.count("shi", "是"),
        1,
        "and a replayed clear leaves it alone"
    );
    a.receive(&b.snapshot());
    b.receive(&a.snapshot());
    c.receive(&a.snapshot());
    assert_eq!(
        (
            a.count("shi", "是"),
            b.count("shi", "是"),
            c.count("shi", "是")
        ),
        (1, 1, 1)
    );
}

/// A clear from an *earlier* generation, delivered after the set has moved on, is a delayed
/// snapshot: it may not remove what later generations keep.
#[test]
fn an_older_clear_arriving_late_does_not_remove_newer_learning() {
    let (mut a, mut b) = common_word();
    a.state.clear(&mut a.profile);
    let older = a.snapshot();
    b.receive(&older);
    // B re-learns, then A clears a second time and both settle.
    b.learn("shi", "是");
    a.receive(&b.snapshot());
    assert_eq!(a.count("shi", "是"), 1);
    a.state.clear(&mut a.profile);
    b.receive(&a.snapshot());
    assert_eq!((a.count("shi", "是"), b.count("shi", "是")), (0, 0));

    // The first, older clear is re-delivered: it is behind the generation in force, so it is
    // discarded rather than applied to whatever the set has learnt since.
    b.receive(&older);
    a.receive(&older);
    b.learn("xuexi", "学习");
    a.receive(&b.snapshot());
    assert_eq!((a.count("shi", "是"), b.count("shi", "是")), (0, 0));
    assert_eq!((a.count("xuexi", "学习"), b.count("xuexi", "学习")), (1, 1));
}

/// Both devices clear, and one of them learns something in between. Neither clear may remove the
/// other's post-clear confirmation, and the two converge.
#[test]
fn concurrent_clears_on_both_devices_keep_their_own_new_learning() {
    let (mut a, mut b) = common_word();
    b.learn("nihao", "你好");
    a.receive(&b.snapshot());
    assert_eq!((a.count("nihao", "你好"), b.count("nihao", "你好")), (1, 1));

    // Both clear without having seen the other's, then each confirms a different new word.
    a.state.clear(&mut a.profile);
    b.state.clear(&mut b.profile);
    a.learn("xuexi", "学习");
    b.learn("zhongguo", "中国");
    let (a_out, b_out) = (a.snapshot(), b.snapshot());
    a.receive(&b_out);
    b.receive(&a_out);
    a.restart();
    b.restart();
    for (replica, tag) in [(&a, "A"), (&b, "B")] {
        assert_eq!(replica.count("shi", "是"), 0, "{tag} kept the cleared word");
        assert_eq!(
            replica.count("nihao", "你好"),
            0,
            "{tag} kept the cleared word"
        );
        assert_eq!(
            replica.count("xuexi", "学习"),
            1,
            "{tag} lost a post-clear word"
        );
        assert_eq!(
            replica.count("zhongguo", "中国"),
            1,
            "{tag} lost a post-clear word"
        );
    }
}

/// Completing an offline clear is idempotent, and it keeps the generation of the clear it
/// completes: a retry after a failure widens the same boundary instead of issuing a new one.
#[test]
fn completing_an_offline_clear_is_idempotent() {
    let (mut a, mut b) = common_word();
    b.learn("nihao", "你好");
    let on_server = b.snapshot();
    a.state.clear(&mut a.profile);
    let generation = a.state.generation();
    a.learn("xuexi", "学习");
    let published = SyncExport::decode(&on_server).unwrap();
    a.state.extend_clear(&mut a.profile, &published.rows);
    let once = (
        a.count("nihao", "你好"),
        a.count("xuexi", "学习"),
        a.state.generation(),
    );
    // A transport that failed and retried runs the same call again.
    for _ in 0..3 {
        a.state.extend_clear(&mut a.profile, &published.rows);
    }
    assert_eq!(
        (
            a.count("nihao", "你好"),
            a.count("xuexi", "学习"),
            a.state.generation()
        ),
        once
    );
    assert_eq!(once, (0, 1, generation), "one clear, one generation");
    // And the completion survives a restart, so a failed sync resumes where it stopped.
    a.restart();
    assert_eq!((a.count("nihao", "你好"), a.count("xuexi", "学习")), (0, 1));
    a.state.extend_clear(&mut a.profile, &published.rows);
    assert_eq!((a.count("nihao", "你好"), a.count("xuexi", "学习")), (0, 1));
}
