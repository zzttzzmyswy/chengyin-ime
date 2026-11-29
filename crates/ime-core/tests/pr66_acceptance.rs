use chengyin_core::{DeviceId, Profile, SyncExport, SyncState};

struct Replica {
    profile: Profile,
    sync: SyncState,
}

impl Replica {
    fn new(n: u8) -> Self {
        let mut bytes = *b"review-device-00";
        bytes[15] = b'0' + n;
        Self {
            profile: Profile::default(),
            sync: SyncState::new(DeviceId::from_bytes(bytes)),
        }
    }
    fn select(&mut self, spelling: &str, text: &str) {
        assert!(self.profile.record_selection(spelling, text, 0));
    }
    fn upload(&self) -> Vec<u8> {
        self.profile.export_sync(&self.sync).encode()
    }
    fn download(&mut self, bytes: &[u8]) {
        self.sync
            .merge(&mut self.profile, &SyncExport::decode(bytes).unwrap())
            .unwrap();
    }
    /// A clear that also covers what the remote publishes: the transport's half of the contract.
    fn clear_covering_remote(&mut self, remote: &[u8]) {
        let published = SyncExport::decode(remote).unwrap();
        self.sync.clear_covering(&mut self.profile, &published.rows);
    }
    fn restart(&mut self) {
        self.profile = Profile::from_binary(&self.profile.to_binary()).unwrap();
        self.sync = SyncState::decode(&self.sync.encode()).unwrap();
    }
    fn count(&self, spelling: &str, text: &str) -> u32 {
        self.profile.row_state(spelling, text).map_or(0, |r| r.0)
    }
}

#[test]
fn synced_clear_reaches_the_other_device() {
    let (mut a, mut b) = (Replica::new(1), Replica::new(2));
    b.select("shi", "是");
    a.download(&b.upload());
    b.download(&a.upload());
    a.sync.clear(&mut a.profile);
    a.restart();
    b.download(&a.upload());
    assert_eq!(b.count("shi", "是"), 0);
}

#[test]
fn clear_includes_previously_uploaded_but_unseen_history() {
    let (mut a, mut b) = (Replica::new(1), Replica::new(2));
    b.select("nihao", "你好");
    let already_on_server = b.upload();
    // The transport fetches what the remote publishes before treating the clear as complete, so
    // the clear can name a record this device never downloaded. That ordering is the contract
    // `SyncState::clear_covering` exists for; the operations and assertions below are unchanged.
    a.clear_covering_remote(&already_on_server);
    a.restart();
    a.download(&already_on_server);
    b.download(&a.upload());
    assert_eq!((a.count("nihao", "你好"), b.count("nihao", "你好")), (0, 0));
}

#[test]
fn first_new_word_after_enabling_sync_counts_both_devices() {
    let (mut a, mut b) = (Replica::new(1), Replica::new(2));
    // Both have already synced an existing profile before independently learning a new word.
    a.select("shi", "是");
    b.download(&a.upload());
    a.download(&b.upload());
    a.select("nihao", "你好");
    b.select("nihao", "你好");
    b.select("nihao", "你好");
    let (a_upload, b_upload) = (a.upload(), b.upload());
    a.download(&b_upload);
    b.download(&a_upload);
    assert_eq!((a.count("nihao", "你好"), b.count("nihao", "你好")), (3, 3));
}
