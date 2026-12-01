// SPDX-License-Identifier: GPL-2.0-only
//! The `log` backend: one write() to stderr per message. Core only, as it's
//! installed from the constructor. Release builds compile the log calls out.

use core::fmt::{self, Write};

use log::{LevelFilter, Log, Metadata, Record};
use rustix::{io, stdio};

struct Stderr;

/// A message, truncated to fit, so that it goes out in one write() and
/// doesn't interleave with other threads' messages.
struct Line {
    buf: [u8; 256],
    len: usize,
}

impl Write for Line {
    fn write_str(&mut self, s: &str) -> fmt::Result {
        let n = s.len().min(self.buf.len() - self.len);
        self.buf[self.len..][..n].copy_from_slice(&s.as_bytes()[..n]);
        self.len += n;
        Ok(())
    }
}

impl Log for Stderr {
    fn enabled(&self, _: &Metadata) -> bool {
        true
    }

    fn log(&self, record: &Record) {
        let mut line = Line {
            buf: [0; 256],
            len: 0,
        };
        let _ = writeln!(line, "nvhook: {}: {}", record.level(), record.args());
        // a full line keeps its newline
        if line.len == line.buf.len() {
            line.buf[line.len - 1] = b'\n';
        }
        let _ = io::write(stdio::stderr(), &line.buf[..line.len]);
    }

    fn flush(&self) {}
}

pub fn init() {
    if log::set_logger(&Stderr).is_ok() {
        log::set_max_level(LevelFilter::Trace);
    }
}
