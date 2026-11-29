// SPDX-License-Identifier: GPL-3.0-or-later
//! Three boundaries of the sync contract that the sibling suites only reach sideways.
//!
//! 1. A pair of fresh installs meets *before* either has learnt anything. That meeting is a
//!    sync, not a no-op, and it has to be remembered: otherwise the first word both devices
//!    confirm is still read as shared history and one side's confirmation disappears.
//! 2. An offline clear, a re-learnt word, and the reconnect that completes the same clear
//!    keep the new confirmation — asserted as a non-empty count, not as "not zero by luck".
//! 3. A merge refused for capacity changes neither the profile nor the sync metadata. The
//!    refusal path is the only one where the two files could disagree, because adopting a
//!    replicated clear writes to both before the capacity check can even be answered.
use chengyin_core::{DeviceId, Profile, SyncError, SyncExport, SyncState, MAX_PROFILE_RECORDS};

struct Device {
    profile: Profile,
    sync: SyncState,
}

impl Device {
    fn new(which: u8) -> Self {
        let mut id = *b"review-device-00";
        id[15] = which;
        Self {
            profile: Profile::default(),
            sync: SyncState::new(DeviceId::from_bytes(id)),
        }
    }
    fn envelope(&self) -> SyncExport {
        SyncExport::decode(&self.profile.export_sync(&self.sync).encode()).unwrap()
    }
    fn select(&mut self, key: &str, text: &str) {
        assert!(self.profile.record_selection(key, text, 0));
    }
    fn receive(&mut self, other: &SyncExport) {
        self.sync.merge(&mut self.profile, other).unwrap();
    }
    fn restart(&mut self) {
        self.profile = Profile::from_binary(&self.profile.to_binary()).unwrap();
        self.sync = SyncState::decode(&self.sync.encode()).unwrap();
    }
    fn count(&self, key: &str, text: &str) -> u32 {
        self.profile.row_state(key, text).map_or(0, |r| r.0)
    }
}

fn exchange(a: &mut Device, b: &mut Device) {
    let (left, right) = (a.envelope(), b.envelope());
    a.receive(&right);
    b.receive(&left);
}

#[test]
fn a_replica_with_no_local_learning_can_forward_a_clear() {
    let (mut author, mut relay, mut original) = (Device::new(1), Device::new(2), Device::new(3));
    original.select("nihao", "你好");
    author.receive(&original.envelope());
    author.sync.clear(&mut author.profile);
    relay.receive(&author.envelope());
    relay.restart();
    original.receive(&relay.envelope());
    assert_eq!(original.count("nihao", "你好"), 0);
    assert_eq!(original.sync.generation(), author.sync.generation());
}

#[test]
fn full_peer_table_refuses_only_new_identities_and_survives_restart() {
    let mut local = Device::new(0);
    for id in 1..=64 {
        local.receive(&Device::new(id).envelope());
    }
    local.restart();
    let before = (local.profile.to_binary(), local.sync.encode());
    let new_peer = Device::new(65).envelope();
    assert_eq!(
        local.sync.merge(&mut local.profile, &new_peer),
        Err(SyncError::Full)
    );
    assert_eq!(local.profile.to_binary(), before.0);
    assert_eq!(local.sync.encode(), before.1);
    let mut known = Device::new(64);
    known.select("nihao", "你好");
    local.receive(&known.envelope());
    local.restart();
    assert_eq!(local.count("nihao", "你好"), 1);
}

/// Two clean installs sync while both are empty, restart, and only then each confirm the same
/// word once and twice. The empty exchange is what makes them a synced pair, so the two
/// confirmations are attributed and sum to three; forgetting it collapsed them into an initial
/// import and answered two.
#[test]
fn clean_install_pair_remembers_its_first_empty_sync() {
    let (mut a, mut b) = (Device::new(1), Device::new(2));
    exchange(&mut a, &mut b);
    a.restart();
    b.restart();
    a.select("nihao", "你好");
    b.select("nihao", "你好");
    b.select("nihao", "你好");
    exchange(&mut a, &mut b);
    assert_eq!((a.count("nihao", "你好"), b.count("nihao", "你好")), (3, 3));
}

/// The reconnect half of the clear contract, through the public interface only: a clear issued
/// while offline, a word re-learnt afterwards, and the reconnect that completes *that* clear.
///
/// `extend_clear` covers what the remote published before it saw the clear and nothing else, so
/// the re-learnt confirmation stands above the boundary and survives — the remote read happens
/// only after the clear, which is the ordering the contract requires. The assertion is on the
/// count itself (exactly one), because "the word is still there" would also pass if the clear
/// had failed to cover anything.
#[test]
fn an_offline_clear_then_relearning_survives_the_reconnect() {
    let (mut a, mut b) = (Device::new(1), Device::new(2));
    exchange(&mut a, &mut b);
    a.select("shi", "是");
    exchange(&mut a, &mut b);
    assert_eq!((a.count("shi", "是"), b.count("shi", "是")), (1, 1));

    // A clears while it cannot read the remote, re-learns the same word, then persists both
    // halves and restarts before the network comes back.
    a.sync.clear(&mut a.profile);
    assert_eq!(a.count("shi", "是"), 0, "the clear took effect offline");
    a.select("shi", "是");
    a.restart();
    assert_eq!(
        a.count("shi", "是"),
        1,
        "the re-learnt confirmation persisted"
    );

    // Only now can A read what the remote still publishes: B's pre-clear snapshot.
    let published = SyncExport::decode(&b.profile.export_sync(&b.sync).encode()).unwrap();
    a.sync.extend_clear(&mut a.profile, &published.rows);
    assert_eq!(
        a.count("shi", "是"),
        1,
        "completing the clear must not erase the confirmation made after it"
    );

    // And it is real work, not a local ghost: it reaches B exactly once.
    exchange(&mut a, &mut b);
    a.restart();
    b.restart();
    assert_eq!(
        (a.count("shi", "是"), b.count("shi", "是")),
        (1, 1),
        "the post-clear confirmation is attributed to A on both sides"
    );
}

/// A merge refused for capacity leaves both persisted files byte-identical.
///
/// The envelope is legitimate in every other respect: it clears one old word and adds two new
/// ones, so adopting it first removes a row from the profile and moves the clear boundary in the
/// metadata, and only then can the capacity question be answered. Anything written along the way
/// has to come back out, which is why the merge runs against private copies.
#[test]
fn refused_merge_with_clear_and_two_additions_preserves_both_files() {
    let (mut a, mut b) = (Device::new(1), Device::new(2));
    b.select("nihao", "你好");
    a.receive(&b.envelope());
    for i in 0..MAX_PROFILE_RECORDS - 1 {
        let word = format!("词{}", char::from_u32(0x4e00 + i as u32).unwrap());
        assert!(a.profile.record("shi", &word));
    }
    assert_eq!(a.profile.entry_count(), MAX_PROFILE_RECORDS);
    b.sync.clear(&mut b.profile);
    b.select("zhongguo", "中国");
    b.select("beijing", "北京");
    let before = (a.profile.to_binary(), a.sync.encode());
    assert_eq!(
        a.sync.merge(&mut a.profile, &b.envelope()),
        Err(SyncError::Full)
    );
    let unchanged = (
        a.profile.to_binary() == before.0,
        a.sync.encode() == before.1,
    );
    assert_eq!(
        unchanged,
        (true, true),
        "profile and sync metadata must both survive refusal"
    );
}
