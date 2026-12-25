use super::blk::{Disk, SECTOR_SIZE};
use super::errno::{Errno, Result, EINVAL, EIO};
use std::fs::{File, OpenOptions};
use std::hash::{BuildHasher, Hasher, RandomState};
use std::io::{self, ErrorKind};
use std::os::fd::AsRawFd;
use std::os::unix::fs::OpenOptionsExt;
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::{Mutex, MutexGuard};

const CREATE_ATTEMPTS: usize = 16;

// An unlinked sparse file laid out like the image; `dirty` has one bit per
// sector that must be read from it instead.
struct Overlay {
  file: File,
  dirty: Vec<u64>,
}

// The image is cached and shared by every sandbox, so it is only ever opened
// read-only. Guest writes go to an overlay that the first write creates and
// that disappears with the session.
pub struct CowDisk {
  image: File,
  sectors: u64,
  overlay_dir: PathBuf,
  overlay: Mutex<Option<Overlay>>,
  overlay_failed: AtomicBool,
}

fn retry(mut call: impl FnMut() -> isize) -> Result<usize> {
  loop {
    let n = call();
    if n >= 0 {
      return Ok(n as usize);
    }
    let err = Errno::last();
    if err != Errno(libc::EINTR) {
      return Err(err);
    }
  }
}

fn bit(sector: u64) -> (usize, u64) {
  ((sector / 64) as usize, 1 << (sector % 64))
}

impl Overlay {
  fn create(dir: &Path, sectors: u64) -> io::Result<Overlay> {
    let words = usize::try_from(sectors.div_ceil(64)).map_err(|_| ErrorKind::OutOfMemory)?;
    for _ in 0..CREATE_ATTEMPTS {
      let path = dir.join(format!("ant-sandbox-disk.{:016x}", RandomState::new().build_hasher().finish()));
      match OpenOptions::new().read(true).write(true).create_new(true).mode(0o600).open(&path) {
        Ok(file) => {
          std::fs::remove_file(&path)?;
          return Ok(Overlay { file, dirty: vec![0; words] });
        }
        Err(err) if err.kind() == ErrorKind::AlreadyExists => {}
        Err(err) => return Err(err),
      }
    }
    Err(ErrorKind::AlreadyExists.into())
  }

  fn is_dirty(&self, sector: u64) -> bool {
    let (word, mask) = bit(sector);
    self.dirty.get(word).is_some_and(|bits| bits & mask != 0)
  }

  fn mark_dirty(&mut self, sector: u64) {
    let (word, mask) = bit(sector);
    if let Some(bits) = self.dirty.get_mut(word) {
      *bits |= mask;
    }
  }

  fn extent(&self, off: u64, len: usize) -> (bool, usize) {
    let first = off / SECTOR_SIZE;
    let dirty = self.is_dirty(first);
    let mut sector = first + 1;
    let mut run = SECTOR_SIZE - off % SECTOR_SIZE;
    while run < len as u64 && self.is_dirty(sector) == dirty {
      sector += 1;
      run += SECTOR_SIZE;
    }
    (dirty, len.min(run as usize))
  }
}

impl CowDisk {
  pub(crate) fn open(image: &Path, overlay_dir: PathBuf) -> io::Result<CowDisk> {
    let image = File::open(image)?;
    let sectors = image.metadata()?.len() / SECTOR_SIZE;
    Ok(CowDisk { image, sectors, overlay_dir, overlay: Mutex::new(None), overlay_failed: AtomicBool::new(false) })
  }

  fn overlay(&self) -> MutexGuard<'_, Option<Overlay>> {
    self.overlay.lock().unwrap_or_else(|poisoned| poisoned.into_inner())
  }

  fn create_overlay(&self) -> Result<Overlay> {
    Overlay::create(&self.overlay_dir, self.sectors).map_err(|err| {
      if !self.overlay_failed.swap(true, Ordering::Relaxed) {
        eprintln!("sandbox vm: failed to create a disk overlay in {}: {err}", self.overlay_dir.display());
      }
      Errno::from_io(&err)
    })
  }
}

unsafe impl Disk for CowDisk {
  fn sectors(&self) -> u64 {
    self.sectors
  }

  unsafe fn read_at(&self, dest: *mut u8, len: usize, off: u64) -> Result<usize> {
    let overlay = self.overlay();
    let (file, dirty, run) = match overlay.as_ref() {
      Some(overlay) => {
        let (dirty, run) = overlay.extent(off, len);
        (if dirty { &overlay.file } else { &self.image }, dirty, run)
      }
      None => (&self.image, false, len),
    };
    let n = retry(|| libc::pread(file.as_raw_fd(), dest.cast(), run, off as libc::off_t))?;
    if n > 0 || run == 0 {
      return Ok(n);
    }
    if dirty {
      return Err(EIO);
    }
    core::ptr::write_bytes(dest, 0, run);
    Ok(run)
  }

  unsafe fn write_at(&self, src: *const u8, len: usize, off: u64) -> Result<usize> {
    if off % SECTOR_SIZE != 0 || len as u64 % SECTOR_SIZE != 0 {
      return Err(EINVAL);
    }
    let first = off / SECTOR_SIZE;
    let end = first.checked_add(len as u64 / SECTOR_SIZE).filter(|&end| end <= self.sectors).ok_or(EIO)?;

    let mut slot = self.overlay();
    let overlay = match &mut *slot {
      Some(overlay) => overlay,
      empty => empty.insert(self.create_overlay()?),
    };
    let mut done = 0;
    while done < len {
      let at = (off + done as u64) as libc::off_t;
      match retry(|| libc::pwrite(overlay.file.as_raw_fd(), src.add(done).cast(), len - done, at))? {
        0 => return Err(EIO),
        n => done += n,
      }
    }
    for sector in first..end {
      overlay.mark_dirty(sector);
    }
    Ok(len)
  }

  fn sync(&self) -> Result<()> {
    Ok(())
  }
}

#[cfg(not(test))]
pub(crate) mod ffi {
  use super::CowDisk;
  use crate::sandbox::errno::{to_c, Errno, EINVAL};
  use core::ffi::{c_char, c_int, CStr};
  use std::ffi::OsStr;
  use std::os::unix::ffi::OsStrExt;

  #[no_mangle]
  pub unsafe extern "C" fn ant_disk_open(path: *const c_char, disk_out: *mut *mut CowDisk) -> c_int {
    if path.is_null() || disk_out.is_null() {
      return to_c(Err(EINVAL));
    }
    let path = OsStr::from_bytes(CStr::from_ptr(path).to_bytes());
    let disk = CowDisk::open(path.as_ref(), std::env::temp_dir()).map_err(|err| Errno::from_io(&err));
    to_c(disk.map(|disk| *disk_out = Box::into_raw(Box::new(disk))))
  }

  #[no_mangle]
  pub unsafe extern "C" fn ant_disk_close(disk: *mut CowDisk) {
    if !disk.is_null() {
      drop(Box::from_raw(disk));
    }
  }
}

#[cfg(test)]
#[path = "tests/disk.rs"]
mod tests;
