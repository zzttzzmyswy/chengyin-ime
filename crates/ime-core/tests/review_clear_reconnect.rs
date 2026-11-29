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
fn retry_after_a_lost_upload_ack_preserves_peer_relearning() {
    let (mut a, mut b) = common_word();
    a.state.clear(&mut a.profile);
    a.restart();

    let first_read = SyncExport::decode(&b.snapshot()).unwrap();
    a.state.extend_clear(&mut a.profile, &first_read.rows);
    // The upload succeeded but A did not receive its acknowledgement.
    b.receive(&a.snapshot());
    assert_eq!(b.count("shi", "是"), 0);
    b.learn("shi", "是");
    b.restart();
    let latest_on_server = b.snapshot();

    a.restart();
    let retry_read = SyncExport::decode(&latest_on_server).unwrap();
    a.state.extend_clear(&mut a.profile, &retry_read.rows);
    a.receive(&latest_on_server);
    b.receive(&a.snapshot());
    assert_eq!((a.count("shi", "是"), b.count("shi", "是")), (1, 1));
}

#[test]
fn reconnect_clears_an_unseen_published_import_base() {
    let (mut a, mut b, mut c) = (Replica::new(b'A'), Replica::new(b'B'), Replica::new(b'C'));
    // B and C first import two existing copies of the same single confirmation.
    b.learn("nihao", "你好");
    c.learn("nihao", "你好");
    let (b0, c0) = (b.snapshot(), c.snapshot());
    b.receive(&c0);
    c.receive(&b0);
    assert_eq!((b.count("nihao", "你好"), c.count("nihao", "你好")), (1, 1));
    let on_server = b.snapshot();

    a.state.clear(&mut a.profile);
    a.restart();
    let published = SyncExport::decode(&on_server).unwrap();
    a.state.extend_clear(&mut a.profile, &published.rows);
    let clear = a.snapshot();
    b.receive(&clear);
    c.receive(&clear);
    a.receive(&b.snapshot());
    assert_eq!(
        (
            a.count("nihao", "你好"),
            b.count("nihao", "你好"),
            c.count("nihao", "你好")
        ),
        (0, 0, 0)
    );
}
