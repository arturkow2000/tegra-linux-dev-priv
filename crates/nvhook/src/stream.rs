// SPDX-License-Identifier: GPL-2.0-only
//! Rewrites the blobs' command streams into what Tegra DRM's firewall
//! accepts, for the channel UAPI:
//!
//! - host1x class methods, which the firewall rejects, are taken out and
//!   their syncpoint waits become submit commands; the wait base the blobs
//!   use is only ours, it's the job's start like downstream's synced base,
//!   until loaded;
//! - module locks, which the firewall rejects too, are dropped: Tegra DRM
//!   has one channel per engine, whose jobs don't interleave;
//! - every address register write must be relocated: the blobs' relocations
//!   are kept, made-up pin addresses become relocations to their handle and
//!   address 0 (state resets) one to a scratch buffer.

use std::{collections::BTreeMap, sync::Arc};

use rustix::io::Errno;

use crate::nvmap::{self, Handle};

const CLASS_HOST1X: u32 = 0x01;
const CLASS_GR2D: u32 = 0x51;
const CLASS_GR2D_SB: u32 = 0x52;
const CLASS_GR3D: u32 = 0x60;

/// host1x class methods
const HOST1X_WAIT_SYNCPT: u32 = 0x08;
const HOST1X_WAIT_SYNCPT_BASE: u32 = 0x09;
const HOST1X_INCR_SYNCPT_BASE: u32 = 0x0b;
const HOST1X_LOAD_SYNCPT_BASE: u32 = 0x0c;

/// The address registers of a class, as Tegra DRM's gr2d.c and gr3d.c know.
fn is_addr_reg(class: u32, reg: u32) -> bool {
    match class {
        CLASS_GR2D | CLASS_GR2D_SB => {
            matches!(
                reg,
                0x1a | 0x1b | 0x26 | 0x2b | 0x2c | 0x2d | 0x31 | 0x32 | 0x47..=0x4c
            )
        }
        CLASS_GR3D => {
            (0x100..0x120).contains(&reg) && reg % 2 == 0
                || matches!(reg, 0x121 | 0x415 | 0x417 | 0x419 | 0x904 | 0xe2a)
                || (0x710..0x720).contains(&reg)
                || (0xe00..0xe10).contains(&reg)
                || (0xe30..0xe40).contains(&reg)
                || (0xe50..0xe70).contains(&reg)
        }
        _ => false,
    }
}

/// Where an address points.
pub enum Target {
    Handle(Arc<Handle>),
    /// The channel's scratch buffer.
    Scratch,
}

pub struct Reloc {
    pub target: Target,
    pub offset: u32,
    pub shift: u32,
    /// Where to write it in [`Job::words`].
    pub word: u32,
}

pub enum Cmd {
    /// The next this many words.
    Gather(u32),
    Wait {
        syncpt: u32,
        value: u32,
    },
    /// For the job's syncpoint, relative to its value at the start.
    WaitRelative {
        syncpt: u32,
        value: u32,
    },
}

#[derive(Default)]
pub struct Job {
    pub words: Vec<u32>,
    pub cmds: Vec<Cmd>,
    pub relocs: Vec<Reloc>,
}

/// The blobs' relocations of a gather by word: target, offset and shift.
pub type Relocs = BTreeMap<usize, (Arc<Handle>, u32, u32)>;

/// One of the blobs' gathers.
pub struct Gather<'a> {
    pub words: &'a [u32],
    pub relocs: &'a Relocs,
}

pub struct Translator {
    /// The engine's class, which jobs start in.
    pub class: u32,
    /// The job's syncpoint and the wait base we told the blobs about.
    pub syncpt: u32,
    pub base: u32,
}

impl Translator {
    pub fn translate(&self, gathers: &[Gather]) -> Result<Job, Errno> {
        let mut t = State {
            job: Job::default(),
            class: self.class,
            start: 0,
            base: Base::Relative(0),
            tr: self,
        };
        for g in gathers {
            t.gather(g)?;
        }
        Ok(t.job)
    }
}

/// The wait base's value.
#[derive(Clone, Copy)]
enum Base {
    /// From the job's start, where host1x would have synced it.
    Relative(u32),
    /// Loaded by the stream.
    Absolute(u32),
}

impl Base {
    fn add(self, n: u32) -> Self {
        match self {
            Self::Relative(v) => Self::Relative(v.wrapping_add(n)),
            Self::Absolute(v) => Self::Absolute(v.wrapping_add(n)),
        }
    }
}

struct State<'a> {
    job: Job,
    class: u32,
    /// Where the current gather starts in the words.
    start: usize,
    base: Base,
    tr: &'a Translator,
}

impl State<'_> {
    fn end_gather(&mut self) {
        let n = self.job.words.len() - self.start;
        if n > 0 {
            self.job.cmds.push(Cmd::Gather(n as u32));
        }
        self.start = self.job.words.len();
    }

    fn gather(&mut self, g: &Gather) -> Result<(), Errno> {
        let w = g.words;
        let mut i = 0;
        while i < w.len() {
            let word = w[i];
            let op = word >> 28;
            let reg = (word >> 16) & 0xfff;
            i += 1;
            // the registers the opcode's data words go to
            let regs: Vec<u32> = match op {
                // SETCLASS
                0 => {
                    let class = (word >> 6) & 0x3ff;
                    if class == CLASS_HOST1X {
                        self.end_gather();
                    } else if self.class == CLASS_HOST1X {
                        self.start = self.job.words.len();
                    }
                    self.class = class;
                    (0..6)
                        .filter(|b| word >> b & 1 != 0)
                        .map(|b| reg + b)
                        .collect()
                }
                // INCR, NONINCR
                1 => (reg..reg + (word & 0xffff)).collect(),
                2 => vec![reg; (word & 0xffff) as usize],
                // MASK
                3 => (0..16)
                    .filter(|b| word >> b & 1 != 0)
                    .map(|b| reg + b)
                    .collect(),
                // IMM: the data is in the opcode
                4 => {
                    if self.class == CLASS_HOST1X {
                        self.host1x(reg, word & 0xffff)?;
                    } else if is_addr_reg(self.class, reg) {
                        log::warn!("immediate address 0x{:x} to 0x{reg:x}", word & 0xffff);
                        return Err(Errno::INVAL);
                    } else {
                        self.job.words.push(word);
                    }
                    continue;
                }
                // EXTEND: module locks
                14 => continue,
                _ => {
                    log::warn!(
                        "unsupported opcode {op} ({word:08x}) in class 0x{:x}",
                        self.class
                    );
                    return Err(Errno::INVAL);
                }
            };
            if i + regs.len() > w.len() {
                log::warn!("opcode {word:08x} runs past its gather");
                return Err(Errno::INVAL);
            }
            if self.class == CLASS_HOST1X {
                for (r, &data) in regs.iter().zip(&w[i..]) {
                    self.host1x(*r, data)?;
                }
            } else {
                self.job.words.push(word);
                for (k, (&r, &data)) in regs.iter().zip(&w[i..]).enumerate() {
                    self.data(r, data, g.relocs.get(&(i + k)))?;
                }
            }
            i += regs.len();
        }
        // a gather of the job holds at most 16383 words, as do the blobs'
        self.end_gather();
        Ok(())
    }

    /// A data word of a register of the engine.
    fn data(
        &mut self,
        reg: u32,
        data: u32,
        reloc: Option<&(Arc<Handle>, u32, u32)>,
    ) -> Result<(), Errno> {
        let word = self.job.words.len() as u32;
        let reloc = match reloc {
            Some((h, offset, shift)) => Some(Reloc {
                target: Target::Handle(h.clone()),
                offset: *offset,
                shift: *shift,
                word,
            }),
            None if !is_addr_reg(self.class, reg) => None,
            None if data == 0 => Some(Reloc {
                target: Target::Scratch,
                offset: 0,
                shift: 0,
                word,
            }),
            None => match nvmap::pinned(data) {
                Some((h, offset)) => Some(Reloc {
                    target: Target::Handle(h),
                    offset,
                    shift: 0,
                    word,
                }),
                None => {
                    log::warn!(
                        "address {data:08x} to 0x{reg:x} of class 0x{:x} isn't of a handle",
                        self.class
                    );
                    return Err(Errno::INVAL);
                }
            },
        };
        self.job.relocs.extend(reloc);
        self.job.words.push(data);
        Ok(())
    }

    /// A host1x class method, taken out of the stream.
    fn host1x(&mut self, reg: u32, data: u32) -> Result<(), Errno> {
        let syncpt = data >> 24;
        match reg {
            HOST1X_WAIT_SYNCPT => self.job.cmds.push(Cmd::Wait {
                syncpt,
                value: data & 0xff_ffff,
            }),
            HOST1X_WAIT_SYNCPT_BASE if (data >> 16) & 0xff == self.tr.base => {
                match self.base.add(data & 0xffff) {
                    // relative waits are for the job's syncpoint only
                    Base::Relative(value) if syncpt == self.tr.syncpt => {
                        self.job.cmds.push(Cmd::WaitRelative { syncpt, value })
                    }
                    Base::Absolute(value) => self.job.cmds.push(Cmd::Wait { syncpt, value }),
                    Base::Relative(_) => {
                        log::warn!("wait for syncpoint {syncpt} relative to the job's");
                        return Err(Errno::INVAL);
                    }
                }
            }
            // the base is the first byte for these
            HOST1X_INCR_SYNCPT_BASE if syncpt == self.tr.base => {
                self.base = self.base.add(data & 0xff_ffff)
            }
            HOST1X_LOAD_SYNCPT_BASE if syncpt == self.tr.base => {
                self.base = Base::Absolute(data & 0xff_ffff)
            }
            _ => {
                log::warn!("unsupported host1x method 0x{reg:x} = {data:08x}");
                return Err(Errno::INVAL);
            }
        }
        Ok(())
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    /// The end of the blob's 3D context setup: a syncpoint increment once
    /// done, a wait for it through the base in host1x class, and back.
    #[test]
    fn host1x_wait_base() {
        let words = [
            0x0000_1800, // SETCLASS gr3d
            0x2000_0001, // NONINCR INCR_SYNCPT
            0x0000_0202, // op done, syncpoint 2
            0x0000_0040, // SETCLASS host1x
            0x2009_0001, // NONINCR WAIT_SYNCPT_BASE
            0x0201_0001, // syncpoint 2, base 1, offset 1
            0x0000_1800, // SETCLASS gr3d
            0x1100_0001, // INCR 0x100, an address
            0x0000_0000,
        ];
        let tr = Translator {
            class: CLASS_GR3D,
            syncpt: 2,
            base: 1,
        };
        let job = tr
            .translate(&[Gather {
                words: &words,
                relocs: &BTreeMap::new(),
            }])
            .unwrap();
        assert_eq!(
            job.words,
            [0x1800, 0x2000_0001, 0x202, 0x1800, 0x1100_0001, 0]
        );
        assert!(matches!(
            job.cmds[..],
            [
                Cmd::Gather(3),
                Cmd::WaitRelative {
                    syncpt: 2,
                    value: 1
                },
                Cmd::Gather(3)
            ]
        ));
        assert!(matches!(
            job.relocs[..],
            [Reloc {
                target: Target::Scratch,
                word: 5,
                ..
            }]
        ));
    }

    /// Module locks go, a loaded base makes waits absolute.
    #[test]
    fn mlock_and_load_base() {
        let words = [
            0xe000_0001, // ACQUIRE_MLOCK 1
            0x0000_0040, // SETCLASS host1x
            0x200c_0001, // NONINCR LOAD_SYNCPT_BASE
            0x0100_0010, // base 1 = 16
            0x2009_0001, // NONINCR WAIT_SYNCPT_BASE
            0x0701_0002, // syncpoint 7, base 1, offset 2
            0x0000_1800, // SETCLASS gr3d
            0xe100_0001, // RELEASE_MLOCK 1
        ];
        let tr = Translator {
            class: CLASS_GR3D,
            syncpt: 2,
            base: 1,
        };
        let job = tr
            .translate(&[Gather {
                words: &words,
                relocs: &BTreeMap::new(),
            }])
            .unwrap();
        assert_eq!(job.words, [0x1800]);
        assert!(matches!(
            job.cmds[..],
            [
                Cmd::Wait {
                    syncpt: 7,
                    value: 18
                },
                Cmd::Gather(1)
            ]
        ));
    }

    #[test]
    fn unrelocated_address() {
        let words = [0x1100_0001, 0x1234_5000];
        let tr = Translator {
            class: CLASS_GR3D,
            syncpt: 2,
            base: 1,
        };
        assert!(
            tr.translate(&[Gather {
                words: &words,
                relocs: &BTreeMap::new()
            }])
            .is_err()
        );
    }
}
