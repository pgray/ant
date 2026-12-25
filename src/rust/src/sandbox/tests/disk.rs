use super::*;
use crate::sandbox::blk::request;
use crate::sandbox::guest::testing::{TestMemory, BASE};
use crate::sandbox::guest::GuestMemory;
use crate::sandbox::vring::testing::*;
use crate::sandbox::vring::{DESC_F_NEXT, DESC_F_WRITE};
use std::os::unix::fs::PermissionsExt;
use std::sync::atomic::AtomicUsize;

const REQ: u64 = BASE + 0x2000;
const DATA: u64 = BASE + 0x3000;
const STATUS: u64 = BASE + 0x7000;
const SECTORS: u64 = 200;
const SECTOR: usize = SECTOR_SIZE as usize;

const T_IN: u32 = 0;
const T_OUT: u32 = 1;
const T_FLUSH: u32 = 4;
const S_OK: u8 = 0;
const S_IOERR: u8 = 1;

struct Fixture {
  dir: PathBuf,
  original: Vec<u8>,
}

impl Fixture {
  fn new() -> Fixture {
    static NEXT: AtomicUsize = AtomicUsize::new(0);
    let name = format!("ant-disk-test.{}.{}", std::process::id(), NEXT.fetch_add(1, Ordering::Relaxed));
    let dir = std::env::temp_dir().join(name);
    std::fs::create_dir_all(dir.join("overlay")).unwrap();
    let original: Vec<u8> = (0..SECTORS * SECTOR_SIZE).map(|i| (i / SECTOR_SIZE) as u8 ^ (i as u8)).collect();
    std::fs::write(dir.join("image"), &original).unwrap();
    Fixture { dir, original }
  }

  fn image(&self) -> PathBuf {
    self.dir.join("image")
  }

  fn overlay_dir(&self) -> PathBuf {
    self.dir.join("overlay")
  }

  fn session(&self) -> Session {
    Session { mem: TestMemory::new(0x8000), disk: CowDisk::open(&self.image(), self.overlay_dir()).unwrap() }
  }

  fn sectors(&self, first: usize, count: usize) -> &[u8] {
    &self.original[first * SECTOR..(first + count) * SECTOR]
  }

  fn assert_untouched(&self) {
    assert!(std::fs::read(self.image()).unwrap() == self.original, "guest writes reached the shared image");
    assert_eq!(std::fs::read_dir(self.overlay_dir()).unwrap().count(), 0, "the overlay is visible on the host");
  }
}

impl Drop for Fixture {
  fn drop(&mut self) {
    let _ = std::fs::remove_dir_all(&self.dir);
  }
}

struct Session {
  mem: TestMemory,
  disk: CowDisk,
}

impl Session {
  fn submit(&self, kind: u32, sector: u64, len: usize, flags: u16) -> u8 {
    self.mem.put(REQ, &kind.to_le_bytes());
    self.mem.put(REQ + 8, &sector.to_le_bytes());
    put_desc(&self.mem, 0, REQ, 16, DESC_F_NEXT, 1);
    put_desc(&self.mem, 1, DATA, len as u32, flags | DESC_F_NEXT, 2);
    put_desc(&self.mem, 2, STATUS, 1, DESC_F_WRITE, 0);
    self.mem.put(STATUS, &[0xaa]);
    request(&self.mem, &self.disk, DESC_BASE, 8, 0).unwrap();
    self.mem.get::<1>(STATUS)[0]
  }

  fn write(&self, sector: u64, bytes: &[u8]) -> u8 {
    self.mem.put(DATA, bytes);
    self.submit(T_OUT, sector, bytes.len(), 0)
  }

  fn read(&self, sector: u64, count: usize) -> Vec<u8> {
    let mut out = vec![0x77; count * SECTOR];
    self.mem.put(DATA, &out);
    assert_eq!(self.submit(T_IN, sector, out.len(), DESC_F_WRITE), S_OK);
    self.mem.read(DATA, &mut out).unwrap();
    out
  }

  fn flush(&self) -> u8 {
    self.mem.put(REQ, &T_FLUSH.to_le_bytes());
    put_desc(&self.mem, 0, REQ, 16, DESC_F_NEXT, 1);
    put_desc(&self.mem, 1, STATUS, 1, DESC_F_WRITE, 0);
    self.mem.put(STATUS, &[0xaa]);
    request(&self.mem, &self.disk, DESC_BASE, 8, 0).unwrap();
    self.mem.get::<1>(STATUS)[0]
  }
}

#[test]
fn guest_writes_never_reach_the_image_or_another_session() {
  let fixture = Fixture::new();
  let first = fixture.session();
  let second = fixture.session();

  assert_eq!(first.write(10, &[0xee; 3 * SECTOR]), S_OK);
  assert_eq!(first.flush(), S_OK);
  assert_eq!(second.write(11, &[0x11; SECTOR]), S_OK);
  fixture.assert_untouched();

  assert_eq!(first.read(10, 3), [0xee; 3 * SECTOR]);
  assert_eq!(second.read(10, 1), fixture.sectors(10, 1));
  assert_eq!(second.read(11, 1), [0x11; SECTOR]);
  assert_eq!(second.read(12, 1), fixture.sectors(12, 1));

  drop(first);
  drop(second);
  fixture.assert_untouched();
  assert_eq!(fixture.session().read(8, 8), fixture.sectors(8, 8));
}

#[test]
fn read_only_images_work_and_reads_create_no_overlay() {
  let fixture = Fixture::new();
  std::fs::set_permissions(fixture.image(), std::fs::Permissions::from_mode(0o444)).unwrap();
  let session = fixture.session();
  assert_eq!(session.disk.sectors(), SECTORS);
  assert_eq!(session.read(0, 32), fixture.sectors(0, 32));
  assert_eq!(session.flush(), S_OK);
  assert!(session.disk.overlay().is_none());

  assert_eq!(session.write(0, &[1; SECTOR]), S_OK);
  assert!(session.disk.overlay().is_some());
  let written = unsafe { libc::write(session.disk.image.as_raw_fd(), [0u8].as_ptr().cast(), 1) };
  assert_eq!(written, -1, "the image descriptor is writable");
  fixture.assert_untouched();
}

#[test]
fn reads_stitch_the_overlay_over_the_image() {
  let fixture = Fixture::new();
  let session = fixture.session();
  let mut model = fixture.original.clone();
  let mut seed = 0x2545_f491_4f6c_dd1du64;
  let mut next = |bound: u64| {
    seed ^= seed << 13;
    seed ^= seed >> 7;
    seed ^= seed << 17;
    seed % bound
  };

  for round in 0..400u64 {
    let count = 1 + next(24);
    let sector = next(SECTORS - count + 1);
    let range = sector as usize * SECTOR..(sector + count) as usize * SECTOR;
    if next(3) == 0 {
      let bytes: Vec<u8> = (0..range.len()).map(|i| (i as u64 * 31 + round) as u8).collect();
      assert_eq!(session.write(sector, &bytes), S_OK);
      model[range].copy_from_slice(&bytes);
    } else {
      assert!(session.read(sector, count as usize) == model[range], "round {round}");
    }
  }
  fixture.assert_untouched();
}

#[test]
fn unaligned_reads_cross_the_overlay_boundary() {
  let fixture = Fixture::new();
  let session = fixture.session();
  assert_eq!(session.write(64, &[0xee; SECTOR]), S_OK);

  let mut out = [0u8; 700];
  let from = 63 * SECTOR + 412;
  let mut done = 0;
  while done < out.len() {
    done += unsafe { session.disk.read_at(out[done..].as_mut_ptr(), out.len() - done, (from + done) as u64).unwrap() };
  }
  assert_eq!(out[..100], fixture.original[from..from + 100]);
  assert_eq!(out[100..612], [0xee; SECTOR]);
  assert_eq!(out[612..], fixture.original[65 * SECTOR..65 * SECTOR + 88]);
}

#[test]
fn invalid_writes_fail_without_side_effects() {
  let fixture = Fixture::new();
  let session = fixture.session();
  assert_eq!(session.write(SECTORS, &[1; SECTOR]), S_IOERR);
  assert_eq!(session.write(SECTORS - 1, &[1; 2 * SECTOR]), S_IOERR);
  assert_eq!(session.write(u64::MAX, &[1; SECTOR]), S_IOERR);
  assert_eq!(session.write(u64::MAX / SECTOR_SIZE, &[1; SECTOR]), S_IOERR);
  assert_eq!(session.write(0, &[1; 100]), S_IOERR);
  assert_eq!(session.write(0, &[1; SECTOR + 1]), S_IOERR);

  let src = [1u8; 2 * SECTOR];
  let write = |len, off| unsafe { session.disk.write_at(src.as_ptr(), len, off) };
  assert_eq!(write(SECTOR, 1), Err(EINVAL));
  assert_eq!(write(1, 0), Err(EINVAL));
  assert_eq!(write(2 * SECTOR, (SECTORS - 1) * SECTOR_SIZE), Err(EIO));
  assert_eq!(write(SECTOR, u64::MAX - (SECTOR_SIZE - 1)), Err(EIO));
  assert!(session.disk.overlay().is_none());

  assert_eq!(session.write(SECTORS - 1, &[1; SECTOR]), S_OK);
  assert_eq!(session.read(SECTORS - 1, 1), [1; SECTOR]);
  fixture.assert_untouched();
}

#[test]
fn overlay_failures_report_ioerr_and_keep_the_disk_readable() {
  let fixture = Fixture::new();
  let session = fixture.session();
  std::fs::remove_dir(fixture.overlay_dir()).unwrap();
  assert_eq!(session.write(5, &[9; SECTOR]), S_IOERR);
  assert_eq!(session.read(5, 1), fixture.sectors(5, 1));

  std::fs::create_dir(fixture.overlay_dir()).unwrap();
  assert_eq!(session.write(5, &[9; SECTOR]), S_OK);

  let read_only = File::open(fixture.image()).unwrap();
  let overlay = std::mem::replace(&mut session.disk.overlay().as_mut().unwrap().file, read_only);
  assert_eq!(session.write(6, &[7; SECTOR]), S_IOERR);
  session.disk.overlay().as_mut().unwrap().file = overlay;
  assert_eq!(session.read(4, 1), fixture.sectors(4, 1));
  assert_eq!(session.read(5, 1), [9; SECTOR]);
  assert_eq!(session.read(6, 1), fixture.sectors(6, 1));
  fixture.assert_untouched();
}

#[test]
fn an_image_that_shrinks_reads_zeros_but_keeps_overlay_data() {
  let fixture = Fixture::new();
  let session = fixture.session();
  assert_eq!(session.write(150, &[0xee; SECTOR]), S_OK);
  OpenOptions::new().write(true).open(fixture.image()).unwrap().set_len(149 * SECTOR_SIZE).unwrap();

  let out = session.read(148, 4);
  assert_eq!(out[..SECTOR], *fixture.sectors(148, 1));
  assert_eq!(out[SECTOR..2 * SECTOR], [0; SECTOR]);
  assert_eq!(out[2 * SECTOR..3 * SECTOR], [0xee; SECTOR]);
  assert_eq!(out[3 * SECTOR..], [0; SECTOR]);
}
