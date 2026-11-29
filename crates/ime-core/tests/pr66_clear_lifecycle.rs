use chengyin_core::{DeviceId, Profile, SyncExport, SyncState};

struct Replica { profile: Profile, state: SyncState }

impl Replica {
    fn new(tag: u8) -> Self {
        let mut id = *b"review-device-00";
        id[15] = tag;
        Self { profile: Profile::default(), state: SyncState::new(DeviceId::from_bytes(id)) }
    }
    fn learn(&mut self, key: &str, text: &str) {
        assert!(self.profile.record_selection(key, text, 0));
    }
    fn snapshot(&self) -> Vec<u8> { self.profile.export_sync(&self.state).encode() }
    fn receive(&mut self, bytes: &[u8]) {
        self.state.merge(&mut self.profile, &SyncExport::decode(bytes).unwrap()).unwrap();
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
    assert_eq!((a.count("shi","是"), b.count("shi","是")), (1, 1));
    (a, b)
}

#[test]
fn offline_increment_of_an_already_shared_word_survives_clear() {
    let (mut a, mut b) = common_word();
    b.learn("shi", "是");
    a.state.clear(&mut a.profile);
    b.receive(&a.snapshot());
    a.receive(&b.snapshot());
    assert_eq!((a.count("shi","是"), b.count("shi","是")), (1, 1));
}

#[test]
fn retrying_the_same_clear_after_relearning_keeps_the_new_confirmation() {
    let (mut a, mut b) = common_word();
    a.state.clear(&mut a.profile);
    let clear = a.snapshot();
    b.receive(&clear);
    assert_eq!(b.count("shi","是"), 0);
    b.learn("shi","是");
    b.restart();
    b.receive(&clear);
    assert_eq!(b.count("shi","是"), 1);
}

#[test]
fn reconnect_finishes_an_offline_clear_without_erasing_new_local_work() {
    let (mut a, mut b) = common_word();
    b.learn("nihao","你好");
    let on_server = b.snapshot();
    a.state.clear(&mut a.profile);
    a.restart();
    a.learn("xuexi","学习");
    // Only now can the clearing device read the previously published remote snapshot. This is
    // the *same* clear being completed, not a second one, so it widens the boundary it already
    // issued instead of clearing again — which would also swallow the word learnt just above.
    let published = SyncExport::decode(&on_server).unwrap();
    a.state.extend_clear(&mut a.profile, &published.rows);
    b.receive(&a.snapshot());
    a.receive(&b.snapshot());
    assert_eq!((a.count("nihao","你好"), b.count("nihao","你好")), (0, 0));
    assert_eq!((a.count("xuexi","学习"), b.count("xuexi","学习")), (1, 1));
}
