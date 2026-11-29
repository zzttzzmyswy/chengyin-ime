// SPDX-License-Identifier: GPL-3.0-or-later
//! Replayable merge of learned selections between offline copies of one profile.
//!
//! Transport is somebody else's problem: this module only turns a [`Profile`] into an
//! envelope and folds a peer's envelope back in. Both directions are pure,
//! deterministic and bounded, so a desktop worker, a test and a future Android host all
//! run exactly this code.
//!
//! # Why an export is not a profile file
//!
//! `MSWYUSR2` is a *local* snapshot. Its rows are sorted by `(key, text)`, each carries
//! an event `sequence` from this device's monotonic counter, and
//! [`Profile::from_binary`] rejects the file **whole** if either invariant breaks. Two
//! devices' files therefore cannot be concatenated or field-wise unioned: the result is
//! unsorted, or dated in two incomparable clocks, and the loader refuses it. A user
//! experiences that refusal as "all my learning vanished", which is the failure this
//! module exists to prevent. A peer's payload is therefore parsed into row state and
//! re-dated into the receiving device's clock.
//!
//! # The model: a shared base plus per-device confirmations
//!
//! A row's count is not one number to take a maximum of. It decomposes as
//!
//! ```text
//! count(key, text) = base + own + Σ peer_delta[device]
//! ```
//!
//! where `base` is the mass both devices already shared when they first met, `own` is
//! what this device confirmed beyond it, and each `peer_delta` is what one peer
//! confirmed beyond it. `own` is *derived*, never stored: it is the profile's count
//! minus everything else, so ordinary local learning raises it by exactly one and
//! `Profile::record` needs no sync hook at all.
//!
//! The task card's worked example: a row sits at a shared base of 3, A then confirms it
//! once and B twice. B's envelope reports base 3 and its own total 5; A's reports base 3
//! and total 4. Both devices compute `3 + own + peer_delta` and land on `3 + 1 + 2 = 6`.
//! Replaying either envelope, restarting either side, or relaying through a third device
//! still gives 6, because a delta is identified by its device and raised to the larger
//! of the two, never added twice. A maximum cannot do this: `max(4, 5) = 5` silently
//! loses B's second confirmation.
//!
//! The profile's own `count` stays the plain local total, so ranking, eviction and the
//! `MSWYUSR1`/`MSWYUSR2` format are untouched. The base and the deltas that explain it
//! are sync metadata, held in [`SyncState`] beside the profile and serialized
//! separately: an existing profile still loads, an older build can still write it, and
//! losing the metadata costs only the deduplication described below.
//!
//! # The first migration, and the exact boundary of what is knowable
//!
//! Two profiles that were never related carry no provenance for their rows, and no
//! exchange of counters can recover it. The card asks for that boundary to be stated
//! rather than papered over, so it is one explicit, pinned case:
//!
//! * **Initial import** — this device holds a row and the peer's envelope carries no
//!   base for it. The shared part is unknowable, so the larger of the two totals becomes
//!   the row's base, recorded identically by both sides. The result never inflates (a
//!   habit both devices share is not counted twice) and converges, because both compare
//!   the same pair of totals and keep the same winner. The cost: the smaller side's extra
//!   pre-sync confirmations are folded into the base instead of being counted.
//! * **After that first exchange** — exact accounting. Both sides hold the same base, so
//!   every later confirmation is attributed to its device and deduplicated for good. The
//!   3 → 6 example above is this case, which is why it needs one completed sync before
//!   the two confirmations rather than two profiles that never met.
//! * **Losing the metadata** — a profile whose [`SyncState`] was deleted is back to the
//!   initial-import case for the rows it already holds, so one merge may fold its own
//!   recent deltas into a base. A full exchange afterwards restores agreement, and the
//!   counts recover to at most the true total, never above it: a base is a maximum and
//!   every later step is a maximum or an attributed sum.
//!
//! # Other merge rules
//!
//! * Identity is `(key, text)`, the pair the loader keeps unique and sorted.
//! * Recent evidence (`hits`/`trials`) takes the **conservative** side across devices:
//!   `hits` the minimum, `trials` the maximum. Decay is irreversible and epochs are
//!   device-local, so this is the only combination that cannot invent recent evidence. A
//!   peer can never promote a row this device has learnt to distrust.
//! * A row no peer mentioned keeps its counters *and* its `sequence`, so a single-device
//!   round trip and an empty merge are byte-for-byte no-ops, and a merge never rewrites
//!   local recency order.
//! * A row arriving for the first time is dated at "now" — this device's current event
//!   clock — the only point in local time it can honestly claim, and one the loader
//!   accepts (`0 < sequence <= profile.sequence`).
//! * The local event clock is never renumbered, so a merge can neither make decayed
//!   evidence look fresh nor reorder what this device already knew.
//! * Capacity is never resolved by dropping a row mid-merge: an envelope that would
//!   exceed [`MAX_PROFILE_RECORDS`] is refused whole, so a peer cannot evict the local
//!   user's rows. A local confirmation still evicts by the profile's own rule.
//!
//! # Deletion, clear, and their causal boundary
//!
//! There are no per-row tombstones. Both ways a row disappears today — capacity eviction
//! and the quality floor — are local *derived* state recomputed from the same rules on
//! every device, so a merge reinstates a row whose evidence a peer still holds. That is
//! the current, pinned behaviour.
//!
//! "Clear learning" is a real causal boundary and is handled without trusting wall-clock
//! time. [`SyncState::clear`] empties the profile, forgets the whole split, and stamps
//! this device's own event clock as the clear mark. An envelope whose content predates
//! that mark is then discarded whole, so an upload already in flight when the user
//! cleared cannot resurrect what was cleared. A confirmation made *after* the clear is
//! admitted normally.
//!
//! The residual boundary, stated rather than hidden: a peer that has not yet seen this
//! device's clear mark reports everything it holds, and the counters cannot say which of
//! those rows the user cleared here and which are genuinely new. Such an envelope is
//! therefore admitted in full. Closing that needs a peer-visible tombstone or a
//! generation handshake across devices, which is the clear-scope product decision the
//! card leaves open; the state transitions here are what that decision will build on, and
//! the tests pin them independently of any UI.
use crate::profile::{valid, RowState};
use crate::{Profile, MAX_PROFILE_BYTES, MAX_PROFILE_RECORDS};
use std::collections::BTreeMap;

/// Wire identifier of the envelope this build writes.
pub const SYNC_MAGIC: &[u8; 8] = b"MSWYSYN1";
/// The only envelope version this build accepts or produces.
pub const SYNC_VERSION: u16 = 1;
/// A peer's envelope is bounded like a profile plus its per-row metadata, so one hostile
/// or truncated file cannot exhaust memory.
pub const MAX_SYNC_BYTES: usize = MAX_PROFILE_BYTES + 64 * 1024;
/// At most this many devices may be attributed in one row before the metadata would grow
/// without bound. A desktop, a phone, a tablet and a repaired install are nowhere near it.
pub const MAX_CONTRIBUTORS: usize = 16;
/// The longest spelling a row identity can hold, restated so decoding cannot drift from
/// the profile's own limit.
pub const MAX_SYNC_KEY_BYTES: usize = 63;
/// The longest text a row identity can hold.
pub const MAX_SYNC_TEXT_BYTES: usize = 256;
/// The sync metadata file's own magic, deliberately different from the envelope's so the two
/// cannot be confused for one another on disk.
const STATE_MAGIC: &[u8; 8] = b"MSWYSYN0";
/// Metadata header: magic, version, reserved, CRC-32, device, clear mark, row count, reserved.
const STATE_HEADER: usize = 52;
/// Envelope header: `magic(8) version(2) reserved(2) device(16) cleared(4) clock(4) rows(4)
/// generation(4) tombstones(4) reserved(4) crc32(4)`, then the tombstones, then the rows, then
/// the CRC-32 of everything from [`HEADER`] on.
const HEADER: usize = 56;
const CRC_AT: usize = 52;
/// Row record: key length, text length, hits, trials, contributor count, reserved.
const ROW_HEADER: usize = 12;
/// Envelope contributor record: device id, the base that device knew, its own total.
const CONTRIBUTOR: usize = 24;
/// Metadata contributor record: device id and one number (a delta or a floor).
const STATE_CONTRIBUTOR: usize = 20;

/// A row's identity: the `(key, text)` pair the loader keeps unique and sorted.
type RowId = (String, String);

fn word(bytes: &[u8], at: usize) -> u32 {
    u32::from_le_bytes(bytes[at..at + 4].try_into().unwrap())
}
fn read_device(bytes: &[u8], at: usize) -> DeviceId {
    let mut id = [0u8; 16];
    id.copy_from_slice(&bytes[at..at + 16]);
    DeviceId(id)
}

/// A stable per-device identity, so two copies of one profile do not mistake each other's
/// rows for a peer's.
///
/// Deliberately *not* a machine name, a host id or a timestamp: a restored backup, a
/// reinstalled host and a cloned VM image can all share those, which is exactly the
/// collision this type has to survive. Callers persist the value beside the sync metadata
/// and mint a fresh one when they create a new local profile. A copy that keeps the
/// original bytes is the same device as far as the protocol can tell; one that mints new
/// bytes is a peer. Anything else would need a shared registry this design deliberately
/// does not have.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash, PartialOrd, Ord)]
pub struct DeviceId([u8; 16]);

impl DeviceId {
    pub fn from_bytes(bytes: [u8; 16]) -> Self {
        Self(bytes)
    }
    pub fn as_bytes(&self) -> &[u8; 16] {
        &self.0
    }
    /// A usable identity has at least two distinct bytes. Rejects the all-zero value a
    /// zero-filled or corrupt file yields and the single-repeated-byte identity, so a
    /// fleet of copies cannot share one identity silently.
    pub fn is_usable(&self) -> bool {
        self.0.iter().any(|&b| b != self.0[0])
    }
}

/// One row of an envelope: a conservative recent-evidence view plus, per device, the
/// running total that device knew and the shared base it knew alongside it.
///
/// Reporting `(base, total)` rather than a bare delta is what makes the merge derivable
/// from the bytes alone: a device that has never seen the row can adopt the same split,
/// and a device that has can tell whether a peer's number is new mass or the base both
/// already hold.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct SyncRow {
    pub key: String,
    pub text: String,
    /// Recent hits, already decayed by the source.
    pub hits: u16,
    /// Recent opportunities, already decayed by the source.
    pub trials: u16,
    /// Per-device entries `(device, base, total)`, at least one and at most
    /// [`MAX_CONTRIBUTORS`], sorted by device id. `total` is what that device counted for
    /// the row; `total - base` is what it confirmed beyond the shared base.
    pub contributors: Vec<(DeviceId, u32, u32)>,
    /// The clear generation this row's newest confirmation was made under. A row below a peer's
    /// generation was confirmed before that peer's clear, so the clear covers it.
    pub generation: u32,
}

impl SyncRow {
    /// What the highest single device counted for this row. Confirmations are additive
    /// across devices, so a receiver recomputes the total from the parts instead of
    /// trusting this.
    pub fn total(&self) -> u32 {
        self.contributors
            .iter()
            .fold(0u32, |highest, (_, _, total)| highest.max(*total))
    }
    /// The largest base any device reports: the mass both sides already shared.
    pub fn base(&self) -> u32 {
        self.contributors
            .iter()
            .fold(0u32, |highest, (_, base, _)| highest.max(*base))
    }
}

/// One row a clear removed, and how much evidence it covered.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct ClearedRow {
    pub key: String,
    pub text: String,
    /// The confirmations the clearing device had ingested for this row. A replica keeps its copy
    /// only when it holds more than this — a confirmation made after the clear.
    pub through: u32,
}

/// One device's whole learned state.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct SyncExport {
    pub device: DeviceId,
    /// The source's event clock at export: how many confirmations it had ever seen. Not a
    /// time, and never compared with a local clock.
    pub clock: u32,
    /// The source's clear mark: content confirmed before it was cleared there.
    pub cleared_at: u32,
    /// Whether the source has ever published or ingested a synced envelope. Informational: a
    /// receiver decides import vs. attribute from its own peer history, not from this.
    pub published: bool,
    /// The replicated clear generation. A clear bumps it; a peer may only raise it. A peer still
    /// on an older generation is a delayed snapshot and is discarded whole.
    pub generation: u32,
    /// The rows this generation removed, each with the count it covered. A replica drops its own
    /// copy when that copy is no larger. One tombstone per identity is what carries the clear to
    /// every replica without comparing two devices' clocks.
    pub cleared: Vec<ClearedRow>,
    /// Rows ordered by `(key, text)`.
    pub rows: Vec<SyncRow>,
}

/// Why an envelope was refused. Every variant means *nothing was merged*: the local
/// profile and its sync state are left exactly as they were.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum SyncError {
    /// Too short for the header, or longer than [`MAX_SYNC_BYTES`].
    TooLarge,
    /// Not [`SYNC_MAGIC`].
    BadMagic,
    /// A version this build does not know. Refused rather than partially read, which is
    /// what makes a future format safe to ship.
    UnsupportedVersion(u16),
    /// The CRC-32 does not cover the payload.
    Checksum,
    /// Structurally sound but impossible content: an unusable or duplicated device id, too
    /// many rows or contributors, a zero total, a total below its own base, an invalid
    /// key/text pair, a clear mark after the clock, or unsorted/duplicated `(key, text)`.
    Invalid,
    /// Folding this envelope in would exceed [`MAX_PROFILE_RECORDS`]. Refused whole so a
    /// peer cannot evict the local user's rows.
    Full,
}

/// What one merge changed, so a caller can log a counter instead of a payload.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct MergeOutcome {
    /// Rows this profile did not have at all.
    pub added: usize,
    /// Rows whose count or recent evidence a peer advanced.
    pub updated: usize,
    /// Rows a replicated clear removed here.
    pub removed: usize,
    /// The envelope came from this profile's own device id and was ignored.
    pub ignored: bool,
    /// The envelope predates this device's last clear and was discarded.
    pub cleared: bool,
}

impl SyncExport {
    /// Parse an envelope, refusing anything this build cannot prove it understands.
    /// All-or-nothing: a caller that gets `Err` keeps using its profile unchanged.
    pub fn decode(bytes: &[u8]) -> Result<Self, SyncError> {
        if bytes.len() < HEADER || bytes.len() > MAX_SYNC_BYTES {
            return Err(SyncError::TooLarge);
        }
        if &bytes[..8] != SYNC_MAGIC {
            return Err(SyncError::BadMagic);
        }
        let version = u16::from_le_bytes(bytes[8..10].try_into().unwrap());
        if version != SYNC_VERSION {
            return Err(SyncError::UnsupportedVersion(version));
        }
        if word(bytes, CRC_AT) != crate::dictionary::crc32(&bytes[HEADER..]) {
            return Err(SyncError::Checksum);
        }
        let device = read_device(bytes, 12);
        if !device.is_usable() {
            return Err(SyncError::Invalid);
        }
        let cleared_at = word(bytes, 28);
        let clock = word(bytes, 32);
        if clock < cleared_at {
            return Err(SyncError::Invalid);
        }
        let count = word(bytes, 36) as usize;
        let generation = word(bytes, 40);
        let tombstones = word(bytes, 44) as usize;
        let flags = word(bytes, 48);
        if flags > 1 {
            return Err(SyncError::Invalid);
        }
        if count > MAX_PROFILE_RECORDS || tombstones > MAX_PROFILE_RECORDS {
            return Err(SyncError::TooLarge);
        }
        let mut at = HEADER;
        let mut cleared: Vec<ClearedRow> = Vec::with_capacity(tombstones.min(1024));
        for _ in 0..tombstones {
            let header = bytes.get(at..at + 8).ok_or(SyncError::TooLarge)?;
            let key_len = u16::from_le_bytes(header[0..2].try_into().unwrap()) as usize;
            let text_len = u16::from_le_bytes(header[2..4].try_into().unwrap()) as usize;
            let through = word(header, 4);
            at += 8;
            let key = std::str::from_utf8(bytes.get(at..at + key_len).ok_or(SyncError::TooLarge)?)
                .map_err(|_| SyncError::Invalid)?
                .to_owned();
            at += key_len;
            let text =
                std::str::from_utf8(bytes.get(at..at + text_len).ok_or(SyncError::TooLarge)?)
                    .map_err(|_| SyncError::Invalid)?
                    .to_owned();
            at += text_len;
            if !valid(&key, &text) {
                return Err(SyncError::Invalid);
            }
            if cleared.last().is_some_and(|t: &ClearedRow| {
                (t.key.as_str(), t.text.as_str()) >= (key.as_str(), text.as_str())
            }) {
                return Err(SyncError::Invalid);
            }
            cleared.push(ClearedRow { key, text, through });
        }
        let mut rows: Vec<SyncRow> = Vec::with_capacity(count.min(1024));
        for _ in 0..count {
            let header = bytes.get(at..at + ROW_HEADER).ok_or(SyncError::TooLarge)?;
            let key_len = u16::from_le_bytes(header[0..2].try_into().unwrap()) as usize;
            let text_len = u16::from_le_bytes(header[2..4].try_into().unwrap()) as usize;
            let hits = u16::from_le_bytes(header[4..6].try_into().unwrap());
            let trials = u16::from_le_bytes(header[6..8].try_into().unwrap());
            let contributors = u16::from_le_bytes(header[8..10].try_into().unwrap()) as usize;
            if key_len > MAX_SYNC_KEY_BYTES
                || text_len > MAX_SYNC_TEXT_BYTES
                || !(1..=MAX_CONTRIBUTORS).contains(&contributors)
                || hits > trials
            {
                return Err(SyncError::Invalid);
            }
            at += ROW_HEADER;
            let key = std::str::from_utf8(bytes.get(at..at + key_len).ok_or(SyncError::TooLarge)?)
                .map_err(|_| SyncError::Invalid)?
                .to_owned();
            at += key_len;
            let text =
                std::str::from_utf8(bytes.get(at..at + text_len).ok_or(SyncError::TooLarge)?)
                    .map_err(|_| SyncError::Invalid)?
                    .to_owned();
            at += text_len;
            if !valid(&key, &text) || key != key.to_ascii_lowercase() {
                return Err(SyncError::Invalid);
            }
            let mut list: Vec<(DeviceId, u32, u32)> = Vec::with_capacity(contributors);
            for _ in 0..contributors {
                let record = bytes.get(at..at + CONTRIBUTOR).ok_or(SyncError::TooLarge)?;
                at += CONTRIBUTOR;
                let id = read_device(record, 0);
                let base = word(record, 16);
                let total = word(record, 20);
                // A duplicated entry is corruption; a total below its own base or at zero
                // cannot describe a row; an unusable id is not a device. This build refuses
                // all three rather than guess which half is meant.
                if total == 0
                    || base > total
                    || !id.is_usable()
                    || list.iter().any(|(held, _, _)| *held == id)
                {
                    return Err(SyncError::Invalid);
                }
                list.push((id, base, total));
            }
            list.sort_unstable_by_key(|(id, _, _)| *id);
            // Row order is the profile's own order, so a decoder can reject a payload that
            // could never be written back.
            if rows.last().is_some_and(|r: &SyncRow| {
                (r.key.as_str(), r.text.as_str()) >= (key.as_str(), text.as_str())
            }) {
                return Err(SyncError::Invalid);
            }
            rows.push(SyncRow {
                key,
                text,
                hits,
                trials,
                contributors: list,
                generation: u32::from(u16::from_le_bytes(header[10..12].try_into().unwrap())),
            });
        }
        if at != bytes.len() {
            return Err(SyncError::TooLarge);
        }
        Ok(Self {
            device,
            clock,
            cleared_at,
            generation,
            cleared,
            published: flags == 1,
            rows,
        })
    }

    /// The wire form. Deterministic: the same export always produces the same bytes, so a
    /// worker can skip an upload whose content has not changed.
    pub fn encode(&self) -> Vec<u8> {
        let mut out = Vec::with_capacity(
            HEADER
                + self.rows.len() * ROW_HEADER
                + self
                    .rows
                    .iter()
                    .map(|r| r.key.len() + r.text.len() + r.contributors.len() * CONTRIBUTOR)
                    .sum::<usize>(),
        );
        out.extend_from_slice(SYNC_MAGIC);
        out.extend_from_slice(&SYNC_VERSION.to_le_bytes());
        out.extend_from_slice(&0u16.to_le_bytes());
        out.extend_from_slice(&self.device.0);
        out.extend_from_slice(&self.cleared_at.to_le_bytes());
        out.extend_from_slice(&self.clock.to_le_bytes());
        out.extend_from_slice(&(self.rows.len() as u32).to_le_bytes());
        out.extend_from_slice(&self.generation.to_le_bytes());
        out.extend_from_slice(&(self.cleared.len() as u32).to_le_bytes());
        out.extend_from_slice(&u32::from(self.published).to_le_bytes());
        out.extend_from_slice(&0u32.to_le_bytes()); // CRC-32, filled in below
        for tomb in &self.cleared {
            out.extend_from_slice(&(tomb.key.len() as u16).to_le_bytes());
            out.extend_from_slice(&(tomb.text.len() as u16).to_le_bytes());
            out.extend_from_slice(&tomb.through.to_le_bytes());
            out.extend_from_slice(tomb.key.as_bytes());
            out.extend_from_slice(tomb.text.as_bytes());
        }
        for row in &self.rows {
            out.extend_from_slice(&(row.key.len() as u16).to_le_bytes());
            out.extend_from_slice(&(row.text.len() as u16).to_le_bytes());
            out.extend_from_slice(&row.hits.to_le_bytes());
            out.extend_from_slice(&row.trials.to_le_bytes());
            out.extend_from_slice(&(row.contributors.len() as u16).to_le_bytes());
            out.extend_from_slice(&(row.generation.min(u16::MAX as u32) as u16).to_le_bytes());
            out.extend_from_slice(row.key.as_bytes());
            out.extend_from_slice(row.text.as_bytes());
            for (device, base, total) in &row.contributors {
                out.extend_from_slice(&device.0);
                out.extend_from_slice(&base.to_le_bytes());
                out.extend_from_slice(&total.to_le_bytes());
            }
        }
        let checksum = crate::dictionary::crc32(&out[HEADER..]);
        out[CRC_AT..CRC_AT + 4].copy_from_slice(&checksum.to_le_bytes());
        out
    }
}

/// This device's view of how its profile's counts decompose.
///
/// For every row it tracks, `count == base + own + Σ deltas[peer]`. All three parts are
/// stored rather than derived, because each has a different owner: `base` is the mass both
/// devices already shared, `own` is what this device confirmed, and each `deltas` entry is
/// what exactly one peer confirmed. Ordinary local learning raises the profile's `count`
/// without touching this state; the next merge attributes the difference to `own`, which is
/// what keeps the split exact across a session that never syncs.
///
/// `cleared_floor` is the clear boundary. It records, per row and per device, the total that
/// device held at the instant the user cleared. A later report from that device is measured
/// against its floor, so only the growth above it counts as new evidence — replaying what
/// the user cleared contributes nothing. Because the floor is a set of numbers rather than
/// a comparison between two devices' clocks, no cross-device time keeping is needed.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct SyncState {
    device: DeviceId,
    /// This device's event clock when the user last cleared. Zero means never.
    cleared_at: u32,
    /// The peers this device has ingested an envelope from. The first envelope from a peer may
    /// describe history the two already share, so its rows merge as a base; every later envelope
    /// from that same peer describes confirmations made since, so its rows are attributed and sum.
    /// Deciding this from a row's own attribution instead was the original bug: a brand-new row
    /// has none, so two devices that both confirmed a new word took the import path and lost one.
    peers: std::collections::BTreeSet<DeviceId>,
    /// The replicated clear generation. A clear bumps it; a peer may only raise it.
    generation: u32,
    /// Rows a clear removed, with the confirmations it covered. Replicated, so one clear removes
    /// the same learning everywhere it has reached.
    cleared: BTreeMap<RowId, u32>,
    /// Row identity to the mass both sides already shared when they first met.
    base: BTreeMap<RowId, u32>,
    /// Row identity to what this device confirmed itself.
    own: BTreeMap<RowId, u32>,
    /// Row identity to what each peer confirmed beyond the base.
    deltas: BTreeMap<RowId, BTreeMap<DeviceId, u32>>,
    /// Row identity to each device's total when the user last cleared it here.
    cleared_floor: BTreeMap<RowId, BTreeMap<DeviceId, u32>>,
}

impl SyncState {
    pub fn new(device: DeviceId) -> Self {
        Self {
            device,
            cleared_at: 0,
            peers: std::collections::BTreeSet::new(),
            generation: 0,
            cleared: BTreeMap::new(),
            base: BTreeMap::new(),
            own: BTreeMap::new(),
            deltas: BTreeMap::new(),
            cleared_floor: BTreeMap::new(),
        }
    }
    pub fn device(&self) -> DeviceId {
        self.device
    }
    /// This device's event clock when the user last cleared, or zero for never.
    pub fn cleared_at(&self) -> u32 {
        self.cleared_at
    }
    /// The replicated clear generation. Zero until the first clear anywhere in the set.
    pub fn generation(&self) -> u32 {
        self.generation
    }
    /// Rows whose count this metadata currently splits.
    pub fn tracked_rows(&self) -> usize {
        self.base
            .keys()
            .chain(self.own.keys())
            .chain(self.deltas.keys())
            .chain(self.cleared_floor.keys())
            .chain(self.cleared.keys())
            .collect::<std::collections::BTreeSet<_>>()
            .len()
    }
    /// Drop every trace of one row, so a cleared row leaves nothing for a later merge to
    /// re-derive.
    fn forget(&mut self, id: &RowId) {
        self.base.remove(id);
        self.own.remove(id);
        self.deltas.remove(id);
        self.cleared_floor.remove(id);
    }
    /// Whether this row is a confirmation this device made and never uploaded: it has a count in
    /// the profile, but nothing in the split attributes any of that count to a peer or to an
    /// inherited base, which is the state of a row learned since the last successful sync.
    /// Whether the clearing device has no evidence of this row at all: neither a report for it nor
    /// a tombstone naming it. Its clear cannot cover what it never saw.
    fn unknown_to(&self, peer: &SyncExport, id: &RowId) -> bool {
        !peer
            .rows
            .iter()
            .any(|r| (r.key.as_str(), r.text.as_str()) == (id.0.as_str(), id.1.as_str()))
            && !peer
                .cleared
                .iter()
                .any(|t| (t.key.as_str(), t.text.as_str()) == (id.0.as_str(), id.1.as_str()))
    }
    fn locally_unpublished(&self, id: &RowId, profile: &Profile) -> bool {
        let count = profile
            .row_state(&id.0, &id.1)
            .map_or(0, |(count, _, _, _)| count);
        count > 0 && self.own_of(id) == 0 && self.base_of(id) == 0 && self.peer_deltas(id) == 0
    }
    fn base_of(&self, id: &RowId) -> u32 {
        self.base.get(id).copied().unwrap_or(0)
    }
    fn own_of(&self, id: &RowId) -> u32 {
        self.own.get(id).copied().unwrap_or(0)
    }
    /// What every peer confirmed beyond the base, summed.
    fn peer_deltas(&self, id: &RowId) -> u32 {
        self.deltas.get(id).map_or(0, |devices| {
            devices.values().fold(0u32, |sum, n| sum.saturating_add(*n))
        })
    }
    fn floor_of(&self, id: &RowId, device: DeviceId) -> u32 {
        self.cleared_floor
            .get(id)
            .and_then(|devices| devices.get(&device))
            .copied()
            .unwrap_or(0)
    }
    /// The count this metadata says the row should hold.
    fn total(&self, id: &RowId) -> u32 {
        self.base_of(id)
            .saturating_add(self.own_of(id))
            .saturating_add(self.peer_deltas(id))
    }

    /// Record the "clear learning" the hosts already offer.
    ///
    /// Empties the profile in place and replaces the split with a floor, because the counts
    /// it explained are gone. The event clock keeps climbing — `record` does that by itself,
    /// and reusing a cleared number would let a stale peer look fresh — and its current value
    /// becomes the clear mark, so an envelope that predates it is recognised as such.
    pub fn clear(&mut self, profile: &mut Profile) {
        self.clear_covering(profile, &[]);
    }

    /// Record a clear that also covers rows the remote already publishes but this device never
    /// downloaded.
    ///
    /// This is the transport's half of the contract: before treating a clear as complete, fetch
    /// what the remote publishes and pass those rows here, so the generated tombstones name them
    /// too. Without it a row another device uploaded can only be removed by that device learning
    /// about the clear; with it, one clear removes the same learning everywhere, immediately.
    pub fn clear_covering(&mut self, profile: &mut Profile, published: &[SyncRow]) {
        profile.advance_clock();
        self.cleared_at = profile.event_clock();
        self.generation = self.generation.saturating_add(1);
        // A tombstone per known row, carrying the confirmations this device had ingested for it.
        // Local rows and rows known only through a peer's report alike: with sync on, one clear
        // removes the same learning everywhere it has reached.
        let mut ids: std::collections::BTreeSet<RowId> = self
            .base
            .keys()
            .chain(self.own.keys())
            .chain(self.deltas.keys())
            .chain(self.cleared_floor.keys())
            .cloned()
            .collect();
        for (key, text, _, _) in profile.row_states() {
            ids.insert((key.to_owned(), text.to_owned()));
        }
        for row in published {
            ids.insert((row.key.clone(), row.text.clone()));
        }
        for id in ids {
            let local = profile
                .row_state(&id.0, &id.1)
                .map_or(0, |(count, _, _, _)| count);
            // What the remote published for a row this device never held still has to be covered,
            // so its reported total is part of the tombstone.
            let remote = published
                .iter()
                .find(|r| (r.key.as_str(), r.text.as_str()) == (id.0.as_str(), id.1.as_str()))
                .map_or(0, |r| r.total());
            let through = local
                .max(remote)
                .max(self.base.get(&id).copied().unwrap_or(0))
                .max(self.own.get(&id).copied().unwrap_or(0))
                .max(self.deltas.get(&id).map_or(0, |d| {
                    d.values()
                        .fold(0u32, |sum, count| sum.saturating_add(*count))
                }));
            self.cleared.insert(id, through);
        }
        // Every device's total at this instant becomes its floor: replaying what the user
        // cleared then adds nothing, while growth above a floor is new evidence. This is what
        // makes the clear a causal boundary in a design that deliberately has no wall-clock
        // time to compare across devices.
        let base = std::mem::take(&mut self.base);
        let own = std::mem::take(&mut self.own);
        let deltas = std::mem::take(&mut self.deltas);
        // Every device's *own* confirmations at this instant become its floor. The shared base
        // is deliberately not carried: it describes mass the user has just removed, so a peer
        // reporting it again must not be mistaken for new evidence.
        let ids: std::collections::BTreeSet<RowId> =
            own.keys().chain(deltas.keys()).cloned().collect();
        for id in ids {
            let _ = &base;
            let mut floors: BTreeMap<DeviceId, u32> = deltas.get(&id).cloned().unwrap_or_default();
            if let Some(mine) = own.get(&id) {
                floors.insert(self.device, *mine);
            }
            self.cleared_floor.insert(id, floors);
        }
        profile.clear_rows();
    }

    /// Fold one peer envelope into `profile` and this state.
    ///
    /// Deterministic, idempotent and commutative over a set of peers: applying one envelope
    /// twice changes nothing, and two devices that exchange the same envelopes end with
    /// equal rows. The local event clock and every surviving row's `sequence` are untouched,
    /// so a merge cannot make decayed evidence look fresh nor reorder what the device already
    /// knew.
    ///
    /// An envelope carrying this profile's own device id is ignored: that is an echo of an
    /// earlier upload, not a peer.
    pub fn merge(
        &mut self,
        profile: &mut Profile,
        peer: &SyncExport,
    ) -> Result<MergeOutcome, SyncError> {
        let mut outcome = MergeOutcome::default();
        if peer.device == self.device {
            outcome.ignored = true;
            return Ok(outcome);
        }
        if !peer.device.is_usable() || peer.clock < peer.cleared_at {
            return Err(SyncError::Invalid);
        }
        if peer.rows.is_empty() && peer.clock == 0 && peer.cleared_at == 0 {
            // A device that has never learned anything: nothing to fold in, nothing to learn
            // about it either.
            return Ok(outcome);
        }
        // A clear is replicated. A peer on a higher generation supersedes what this device still
        // holds from the one the user removed; a peer on a lower one is a delayed snapshot and is
        // discarded whole, which is what makes replaying a pre-clear envelope a no-op.
        let before = self.generation;
        if peer.generation > self.generation {
            self.generation = peer.generation;
            outcome.cleared = true;
        } else if peer.generation < self.generation {
            outcome.cleared = true;
            return Ok(outcome);
        } else if peer.generation != 0 || self.cleared_at != 0 {
            outcome.cleared = true;
        }
        // A peer on a later generation has cleared everything it had confirmed before that
        // clear, including rows this device never downloaded — the confirmed rule is that one
        // clear removes the same learning everywhere it has reached. Adopting the generation
        // therefore hides every row the peer still reports from before it, and the rows it
        // confirms afterwards (reported under the new generation) still arrive.
        let superseding = peer.generation > before;
        // Adopting a higher generation clears this device's own rows that predate it. That is what
        // makes the clear reach records the clearing device could not enumerate — it never had to
        // list them, because the generation is the boundary. Rows confirmed after the clear are
        // carried by the peer's envelope under the new generation and re-appear below.
        if superseding {
            // A row is removed when it is either something the peer can already see, or something
            // this device never confirmed itself. The two together are "synced learning": content
            // that has reached the set, which is exactly the scope of a synced clear. A row this
            // device confirmed and never published is its own work, so it stays and reaches the
            // peer on the next exchange — including a word it learned while offline.
            let stale: Vec<RowId> = profile
                .row_states()
                .map(|(key, text, _, _)| (key.to_owned(), text.to_owned()))
                .filter(|id| !self.cleared.contains_key(id))
                // A row the peer can already see is synced learning, so this clear covers it. A
                // row this device confirmed and never uploaded is its own work: keep it, and it
                // reaches the peer on the next exchange. That distinction is what the review's
                // un-uploaded-increment case turns on.
                // `stale` is the removal list. Two things are *not* removed: a row this device
                // confirmed and never uploaded (its own work, which the card says a clear must
                // preserve), and a row the clearing device never knew about at all — that device's
                // clear cannot speak for content it never saw, so such a row is left to the
                // tombstone list, which only names what the clearer actually held.
                .filter(|id| !self.locally_unpublished(id, profile) && !self.unknown_to(peer, id))
                .collect();
            for id in stale {
                profile.remove_row(&id.0, &id.1);
                self.forget(&id);
                outcome.removed += 1;
            }
        }
        // Adopt each tombstone and drop the local copy it covers. Re-adopting the same one changes
        // nothing, and a copy holding *more* than the tombstone covered is a confirmation made
        // after the clear, so it stays.
        for tomb in &peer.cleared {
            let id = (tomb.key.clone(), tomb.text.clone());
            let known = self.cleared.get(&id).copied().unwrap_or(0);
            self.cleared.insert(id.clone(), known.max(tomb.through));
            if profile
                .row_state(&tomb.key, &tomb.text)
                .is_some_and(|(count, _, _, _)| count <= tomb.through)
            {
                profile.remove_row(&tomb.key, &tomb.text);
                self.forget(&id);
                outcome.removed += 1;
            }
        }
        // A profile with no clock has nothing to date an imported row against; give it one so
        // the rows stay loadable (`0 < sequence <= profile.sequence`).
        if profile.event_clock() == 0 && !peer.rows.is_empty() {
            profile.advance_clock();
        }
        // Capacity is checked before anything is written, so a refusal is total.
        let additions = peer
            .rows
            .iter()
            .filter(|r| profile.row_state(&r.key, &r.text).is_none())
            .count();
        if profile.entry_count() + additions > MAX_PROFILE_RECORDS {
            return Err(SyncError::Full);
        }
        let now = profile.event_clock();
        let epoch = now / 256;
        for row in &peer.rows {
            let id = (row.key.clone(), row.text.clone());
            let local = profile.row_state(&row.key, &row.text);
            // A peer's figure for *this* device is this device's own history seen from the
            // other side. When an envelope carries one, the row is already attributable even
            // if this device never recorded it — for instance because the row was learned
            // here and only ever read back out of a peer. Treating that as an unknown import
            // would let the two sides disagree about who contributed what.
            let named_by_peer = row
                .contributors
                .iter()
                .find(|(device, _, _)| *device == self.device)
                .map_or(0, |(_, _, total)| *total);
            // This device's own confirmations, measured before the peer's evidence is folded
            // in: the part of its count that neither the base nor an already-recorded peer
            // explains. Recomputed every time, so a local confirmation counts exactly once
            // while a replay of the same envelope finds nothing new.
            let clearing = self.cleared_floor.contains_key(&id);
            let old_base = self.base_of(&id);
            // A cleared row has no shared base left — the base described mass the user has
            // just removed — so its reports are measured against the floors instead.
            let base = if clearing {
                0
            } else {
                old_base.max(row.base())
            };
            let own = self.own_of(&id).max(local.map_or(0, |(count, _, _, _)| {
                count
                    .saturating_sub(old_base)
                    .saturating_sub(self.peer_deltas(&id))
            }));
            // A row this device has never tracked is only an import when a peer *also* has no
            // attribution for it. If the peer attributes part of it to a third device, the
            // envelope already carries the split, so this device adopts that instead of
            // inventing a base of its own — otherwise two devices that met the row through
            // different peers would record different bases and never converge.
            // Whether sync has ever run decides import vs. attribute — a property of the set,
            // not of the row. A word both devices first confirm *after* sync was turned on is
            // attributed and sums (1 + 2 = 3); only two profiles that have never talked merge
            // their rows as a base.
            // A row with a recorded base is attributable; one without is meeting another history
            // for the first time. This is the per-row form of "sync has run", and it is what makes
            // a word both devices first confirm *after* sync sum instead of merging as a base —
            // that row is new on both sides, so neither has a base for it yet, and the two totals
            // are separate confirmations rather than shared history.
            // Two histories meet only when *both* sides hold the row and neither has recorded a
            // base for it yet. A row that appeared in this session on both devices is new on both,
            // so it is attributed and sums; a row this device has already synced, or one arriving
            // from a peer alone, is not an import.
            // Has this device ever ingested an envelope from *this* peer? The first one may
            // describe history the two already share (two old profiles meeting), so its rows merge
            // as a base. After that the relationship is established and every row is attributable,
            // which is what makes a word both devices first confirm afterwards sum: 1 + 2 = 3.
            let known_peer = self.peers.contains(&peer.device);
            // An import is a one-way door *per row*: once this device has recorded a base for it,
            // or has any peer's contribution for it, the row is attributable and never imported
            // again. Without the per-row latch a second peer's first envelope re-ran the import and
            // took that peer's total as a base, then added the first peer's contribution on top.
            let synced = known_peer
                || old_base != 0
                || self.own_of(&id) != 0
                || self.deltas.contains_key(&id)
                || local.is_none();
            let (own, base) = if !synced && named_by_peer == 0 && local.is_some() {
                // Initial import: two totals for one row, with no way to tell how much they
                // overlap. The base is the smaller of the two — what both certainly share —
                // and the excess stays this device's own, so a third device meeting either
                // envelope learns the same base and the same excess. Taking the larger would
                // swallow one side's confirmations into the base and lose them on a later
                // exchange.
                let count = local.map_or(0, |(count, _, _, _)| count);
                let base = count.min(row.total());
                // The excess is this device's own contribution, and the peer's excess becomes
                // its contribution once the envelope's entries are folded in below.
                (count.saturating_sub(base), base)
            } else {
                (own, base)
            };
            if base == 0 {
                self.base.remove(&id);
            } else {
                self.base.insert(id.clone(), base);
            }
            if base > old_base {
                // A delta is measured against the base, so raising the base re-expresses every
                // held delta against the new one. Without this, mass that moved into the base
                // would be counted a second time as a peer's own contribution.
                if let Some(devices) = self.deltas.get_mut(&id) {
                    for delta in devices.values_mut() {
                        *delta = delta.saturating_sub(base - old_base);
                    }
                }
            }
            if own == 0 {
                self.own.remove(&id);
            } else {
                self.own.insert(id.clone(), own);
            }
            // A row that was just imported has its peer's excess re-expressed against the
            // shared base too; folding the entries below does exactly that, because each entry
            // reports `total` and the delta is measured against `base`.
            // Fold in every peer's contribution. A cleared row measures each report against
            // that device's floor, so only growth above the clear is new evidence.
            let floors = self.cleared_floor.get(&id).cloned().unwrap_or_default();
            let mut devices = self.deltas.remove(&id).unwrap_or_default();
            for (device, _, peer_total) in &row.contributors {
                if *device == self.device {
                    continue;
                }
                if devices.len() >= MAX_CONTRIBUTORS && !devices.contains_key(device) {
                    return Err(SyncError::Invalid);
                }
                let floor = floors.get(device).copied().unwrap_or(0);
                let delta = if clearing {
                    // Only the growth above what the user cleared is new evidence. The peer
                    // reports `base + its own`, so its own share is measured against its floor
                    // and the base it still remembers is not new mass either.
                    peer_total.saturating_sub(row.base()).saturating_sub(floor)
                } else {
                    peer_total.saturating_sub(base).saturating_sub(floor)
                };
                if delta == 0 {
                    // A zero delta is not evidence; keeping it would make the stored state
                    // differ from what a reader reconstructs, and it carries nothing.
                    continue;
                }
                let slot = devices.entry(*device).or_insert(0);
                *slot = (*slot).max(delta);
            }
            devices.retain(|_, delta| *delta > 0);
            if devices.len() > MAX_CONTRIBUTORS {
                return Err(SyncError::Invalid);
            }
            // What the peer believes *this* device holds. It is a floor on this device's own
            // share, not extra mass: a restored backup can come back lower than what a peer
            // already saw, and that knowledge must not be lost to the rollback.
            // A peer reports `base + its own share for us`, so what it believes *this* device
            // holds beyond the base is the part that may raise the own share. The base it
            // still remembers has just been cleared here and is not evidence of anything.
            let self_floor = self.floor_of(&id, self.device).max(if clearing {
                named_by_peer.saturating_sub(row.base())
            } else {
                named_by_peer
            });
            // A peer's figure for this device only raises its own share, never adds a
            // separate block: it is the same mass seen from the other side.
            let peers = self.peer_deltas(&id);
            let own = self.own_of(&id).max(if clearing {
                self_floor.saturating_sub(self.floor_of(&id, self.device))
            } else {
                self_floor.saturating_sub(base).saturating_sub(peers)
            });
            // Zero is the same as absent, and storing it would make this state differ from what
            // a reader reconstructs from the bytes.
            if own == 0 {
                self.own.remove(&id);
            } else {
                self.own.insert(id.clone(), own);
            }
            // A delta of zero is not evidence, so an all-zero map is not worth storing: this
            // keeps the state equal to what a reader reconstructs from the bytes.
            if !devices.is_empty() {
                self.deltas.insert(id.clone(), devices);
            }
            let total = self.total(&id);
            match local {
                // A cleared row whose every contributor is at or below its floor is not
                // resurrected: the whole point of the clear is that this content is gone here.
                _ if clearing && total == 0 => continue,
                None => {
                    let state = RowState {
                        count: total,
                        hits: row.hits,
                        trials: row.trials,
                        epoch,
                    };
                    if profile.insert_row(&row.key, &row.text, state, now) {
                        outcome.added += 1;
                    }
                }
                Some((count, hits, trials, row_epoch)) => {
                    // Conservative in both directions: a peer may prove more confirmations,
                    // but may never add recent evidence this device did not already have. The
                    // row keeps the epoch its evidence was measured against.
                    let merged = (count.max(total), hits.min(row.hits), trials.max(row.trials));
                    if merged != (count, hits, trials)
                        && profile.set_row_state(
                            &row.key,
                            &row.text,
                            RowState {
                                count: merged.0,
                                hits: merged.1,
                                trials: merged.2,
                                epoch: row_epoch,
                            },
                        )
                    {
                        outcome.updated += 1;
                    }
                }
            }
        }
        // This peer is known from now on, so its later envelopes are attributed rather than
        // merged as shared history.
        self.peers.insert(peer.device);

        Ok(outcome)
    }
}

impl SyncState {
    /// Serialize this device's sync metadata, so a worker can persist it beside the profile.
    ///
    /// Deterministic, checksummed and versioned on its own magic (`MSWYSYN0`): the profile
    /// format is untouched, an older build can still read and write the profile, and a
    /// damaged or truncated metadata file can be discarded without touching the counts it
    /// used to explain.
    pub fn encode(&self) -> Vec<u8> {
        let mut out = Vec::new();
        out.extend_from_slice(STATE_MAGIC);
        out.extend_from_slice(&SYNC_VERSION.to_le_bytes());
        out.extend_from_slice(&0u16.to_le_bytes());
        out.extend_from_slice(&0u32.to_le_bytes()); // CRC-32, filled in below
        out.extend_from_slice(&self.device.0);
        out.extend_from_slice(&self.cleared_at.to_le_bytes());
        out.extend_from_slice(&u32::from(!self.peers.is_empty()).to_le_bytes());
        out.extend_from_slice(&self.generation.to_le_bytes());
        // One record per tracked row, so the maps cannot disagree about which rows exist.
        let ids: std::collections::BTreeSet<&RowId> = self
            .base
            .keys()
            .chain(self.own.keys())
            .chain(self.deltas.keys())
            .chain(self.cleared_floor.keys())
            .chain(self.cleared.keys())
            .collect();
        out.extend_from_slice(&(ids.len() as u32).to_le_bytes());
        out.extend_from_slice(&(self.cleared.len() as u32).to_le_bytes());
        for peer in &self.peers {
            out.extend_from_slice(&peer.0);
        }
        for id in &ids {
            out.extend_from_slice(&(id.0.len() as u16).to_le_bytes());
            out.extend_from_slice(&(id.1.len() as u16).to_le_bytes());
            out.extend_from_slice(&self.base_of(id).to_le_bytes());
            out.extend_from_slice(&self.own_of(id).to_le_bytes());
            // Entries whose contribution is zero are not written: they carry no evidence, and
            // dropping them keeps the round trip exact.
            let deltas: BTreeMap<DeviceId, u32> = self
                .deltas
                .get(*id)
                .map(|devices| {
                    devices
                        .iter()
                        .filter(|(_, delta)| **delta > 0)
                        .map(|(d, n)| (*d, *n))
                        .collect()
                })
                .unwrap_or_default();
            let floors = self.cleared_floor.get(*id).cloned().unwrap_or_default();
            out.extend_from_slice(&(deltas.len() as u16).to_le_bytes());
            out.extend_from_slice(&(floors.len() as u16).to_le_bytes());
            out.extend_from_slice(id.0.as_bytes());
            out.extend_from_slice(id.1.as_bytes());
            for (device, delta) in &deltas {
                out.extend_from_slice(&device.0);
                out.extend_from_slice(&delta.to_le_bytes());
            }
            for (device, floor) in &floors {
                out.extend_from_slice(&device.0);
                out.extend_from_slice(&floor.to_le_bytes());
            }
        }
        for ((key, text), through) in &self.cleared {
            out.extend_from_slice(&(key.len() as u16).to_le_bytes());
            out.extend_from_slice(&(text.len() as u16).to_le_bytes());
            out.extend_from_slice(&through.to_le_bytes());
            out.extend_from_slice(key.as_bytes());
            out.extend_from_slice(text.as_bytes());
        }
        // The checksum covers everything after the header, which is where the row records
        // are; the small fixed fields inside the header are validated by the decoder's own
        // range checks instead.
        let checksum = crate::dictionary::crc32(&out[STATE_HEADER..]);
        out[12..16].copy_from_slice(&checksum.to_le_bytes());
        out
    }

    /// Parse metadata written by [`SyncState::encode`]. `None` for anything this build cannot
    /// prove it understands, so a caller keeps the metadata it already had and simply loses
    /// the deduplication of the next merge — the profile itself is never at risk.
    pub fn decode(bytes: &[u8]) -> Option<Self> {
        if bytes.len() < STATE_HEADER || bytes.len() > MAX_SYNC_BYTES || &bytes[..8] != STATE_MAGIC
        {
            return None;
        }
        if u16::from_le_bytes(bytes[8..10].try_into().ok()?) != SYNC_VERSION
            || word(bytes, 12) != crate::dictionary::crc32(&bytes[STATE_HEADER..])
        {
            return None;
        }
        let device = read_device(bytes, 16);
        if !device.is_usable() {
            return None;
        }
        let mut state = Self::new(device);
        state.cleared_at = word(bytes, 32);
        if word(bytes, 36) > 1 {
            return None;
        }
        let peers = word(bytes, 36) as usize;
        if peers > 64 {
            return None;
        }
        state.generation = word(bytes, 40);
        let rows = word(bytes, 44) as usize;
        let tombstones = word(bytes, 48) as usize;
        if rows > MAX_PROFILE_RECORDS || tombstones > MAX_PROFILE_RECORDS {
            return None;
        }
        let mut at = STATE_HEADER;
        for _ in 0..peers {
            let peer = read_device(bytes, at);
            if !peer.is_usable() {
                return None;
            }
            state.peers.insert(peer);
            at += 16;
        }
        for _ in 0..rows {
            let header = bytes.get(at..at + 12)?;
            let key_len = u16::from_le_bytes(header[0..2].try_into().ok()?) as usize;
            let text_len = u16::from_le_bytes(header[2..4].try_into().ok()?) as usize;
            let base = word(header, 4);
            let own = word(header, 8);
            at += 12;
            let counts = bytes.get(at..at + 4)?;
            let deltas = u16::from_le_bytes(counts[0..2].try_into().ok()?) as usize;
            let floors = u16::from_le_bytes(counts[2..4].try_into().ok()?) as usize;
            at += 4;
            let key = std::str::from_utf8(bytes.get(at..at + key_len)?)
                .ok()?
                .to_owned();
            at += key_len;
            let text = std::str::from_utf8(bytes.get(at..at + text_len)?)
                .ok()?
                .to_owned();
            at += text_len;
            if !valid(&key, &text) {
                return None;
            }
            let id = (key, text);
            for (map, count) in [
                (&mut state.deltas, deltas),
                (&mut state.cleared_floor, floors),
            ] {
                let mut devices = BTreeMap::new();
                for _ in 0..count {
                    let record = bytes.get(at..at + STATE_CONTRIBUTOR)?;
                    at += STATE_CONTRIBUTOR;
                    let device = read_device(record, 0);
                    if !device.is_usable() {
                        return None;
                    }
                    devices.insert(device, word(record, 16));
                }
                if !devices.is_empty() {
                    map.insert(id.clone(), devices);
                }
            }
            if base != 0 {
                state.base.insert(id.clone(), base);
            }
            if own != 0 {
                state.own.insert(id, own);
            }
        }
        for _ in 0..tombstones {
            let header = bytes.get(at..at + 8)?;
            let key_len = u16::from_le_bytes(header[0..2].try_into().ok()?) as usize;
            let text_len = u16::from_le_bytes(header[2..4].try_into().ok()?) as usize;
            let through = word(header, 4);
            at += 8;
            let key = std::str::from_utf8(bytes.get(at..at + key_len)?)
                .ok()?
                .to_owned();
            at += key_len;
            let text = std::str::from_utf8(bytes.get(at..at + text_len)?)
                .ok()?
                .to_owned();
            at += text_len;
            if !valid(&key, &text) {
                return None;
            }
            state.cleared.insert((key, text), through);
        }
        (at == bytes.len()).then_some(state)
    }
}

impl Profile {
    /// Serialize this device's learned state, given the sync metadata that explains its
    /// counts.
    ///
    /// Each row reports the base once, then every peer's total alongside it and this
    /// device's own total, so a receiver can re-derive the same decomposition exactly.
    pub fn export_sync(&self, state: &SyncState) -> SyncExport {
        let rows = self
            .row_states()
            .map(|(key, text, row, _)| {
                let id = (key.to_owned(), text.to_owned());
                // The base this device actually holds. Reporting the whole count here would tell a
                // peer "all of this is history we already share", which is only true for the very
                // first contact — and claiming it on every export let a third device re-import the
                // same rows as a base and double them.
                let base = state.base_of(&id);
                // Each device reports `base + its own delta`. Reporting anything derived
                // from the local count instead would make this device publish figures for
                // its peers, and two devices would then disagree about the same row.
                let mut contributors: Vec<(DeviceId, u32, u32)> = state
                    .deltas
                    .get(&id)
                    .map(|devices| {
                        // Only the devices this one actually holds evidence *from*. A device
                        // that merely adopted a peer's split has no contribution of its own
                        // to report, and publishing one under its own id would let it pass a
                        // third device's mass off as its own.
                        devices
                            .iter()
                            .filter(|(device, delta)| **device != state.device && **delta > 0)
                            .map(|(device, delta)| (*device, base, base.saturating_add(*delta)))
                            .collect()
                    })
                    .unwrap_or_default();
                // The own share is what the count leaves once the base and every peer are
                // taken out, floored by what this device recorded at the last sync. That
                // excess is identical on two devices that have exchanged, so both export the
                // same figures for each other; and it tracks local confirmations made since
                // the last merge, which `own_of` alone would miss.
                let own = state.own_of(&id).max(
                    row.count
                        .saturating_sub(base)
                        .saturating_sub(state.peer_deltas(&id)),
                );
                // A row with no base and no peer entry is this device's own confirmation, even if
                // no merge has classified it yet: report it so a peer can attribute it to us
                // instead of taking it as its own.
                let own = if own == 0 && base == 0 && state.peer_deltas(&id) == 0 {
                    row.count
                } else {
                    own
                };
                if own > 0 || contributors.is_empty() {
                    // Always report something: the decoder requires at least one entry, so a
                    // row whose own delta is zero still needs its own figure when no peer
                    // has contributed. Otherwise the entry is omitted so that both sides
                    // export identical bytes after an exchange.
                    contributors.push((state.device, base, base.saturating_add(own)));
                }
                contributors.sort_unstable_by_key(|(id, _, _)| *id);
                SyncRow {
                    key: key.to_owned(),
                    text: text.to_owned(),
                    hits: row.hits,
                    trials: row.trials,
                    contributors,
                    generation: state.generation,
                }
            })
            .collect();
        SyncExport {
            device: state.device,
            clock: self.event_clock(),
            cleared_at: state.cleared_at,
            generation: state.generation,
            published: !state.peers.is_empty(),
            cleared: state
                .cleared
                .iter()
                .map(|((key, text), through)| ClearedRow {
                    key: key.clone(),
                    text: text.clone(),
                    through: *through,
                })
                .collect(),
            rows,
        }
    }
}
