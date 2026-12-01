// SPDX-License-Identifier: GPL-2.0-only
//! The `log` backend: every message is a `user_events:nvhook_log` tracepoint
//! event, for ftrace, perf and anything else that reads trace events, cheap
//! while nothing listens. Debug builds also write it to stderr, release ones
//! nothing.
//!
//! Core only, as it's installed from the constructor. The tracepoint needs
//! CONFIG_USER_EVENTS and write access to tracing/user_events_data, without
//! them it just stays disabled.
//!
//! The event is `nvhook_log u32 level; __rel_loc char[] msg`, level as in
//! `log::Level` (1 error to 5 trace), e.g.
//! `perf record -e user_events:nvhook_log`.

use core::{
    fmt::{self, Write},
    pin::Pin,
};

use log::{LevelFilter, Log, Metadata, Record};
use rustix::{io, stdio};
use tracepoint::{EventDataDescriptor, TracepointState};

static TRACEPOINT: TracepointState = TracepointState::new(0);

struct Logger;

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

impl Log for Logger {
    fn enabled(&self, _: &Metadata) -> bool {
        cfg!(debug_assertions) || TRACEPOINT.enabled()
    }

    fn log(&self, record: &Record) {
        if !self.enabled(record.metadata()) {
            return;
        }
        let mut line = Line {
            buf: [0; 256],
            len: 0,
        };
        let _ = write!(line, "{}", record.args());

        if TRACEPOINT.enabled() {
            let level = record.level() as u32;
            // NUL-terminated, right after the field: its length in the high
            // half, the offset from the field's end, 0, in the low one
            let len = line.len.min(line.buf.len() - 1);
            line.buf[len] = 0;
            let rel_loc = (len as u32 + 1) << 16;
            let _ = TRACEPOINT.write(&mut [
                EventDataDescriptor::zero(),
                EventDataDescriptor::from_value(&level),
                EventDataDescriptor::from_value(&rel_loc),
                EventDataDescriptor::from_bytes(&line.buf[..=len]),
            ]);
            line.len = len;
        }

        if cfg!(debug_assertions) {
            let mut out = Line {
                buf: [0; 256],
                len: 0,
            };
            // truncation may have cut a character
            let bytes = &line.buf[..line.len];
            let msg = core::str::from_utf8(bytes).unwrap_or_else(|e| {
                core::str::from_utf8(&bytes[..e.valid_up_to()]).unwrap_or_default()
            });
            let _ = writeln!(out, "nvhook: {}: {msg}", record.level());
            // a full line keeps its newline
            if out.len == out.buf.len() {
                out.buf[out.len - 1] = b'\n';
            }
            let _ = io::write(stdio::stderr(), &out.buf[..out.len]);
        }
    }

    fn flush(&self) {}
}

pub fn init() {
    // SAFETY: unregistered by fini() before the library is unloaded
    unsafe { Pin::static_ref(&TRACEPOINT).register(c"nvhook_log u32 level; __rel_loc char[] msg") };
    if log::set_logger(&Logger).is_ok() {
        log::set_max_level(LevelFilter::Trace);
    }
}

/// The kernel writes the tracepoint's enable state into our memory, which
/// must stop before the library goes.
pub fn fini() {
    TRACEPOINT.unregister();
}
