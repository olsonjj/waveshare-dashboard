//! Timestamped service logs. The launchd stderr/stdout files have no
//! timestamps of their own, so each physical line gets the local time in
//! RFC 3339 (including the UTC offset) at the point it is emitted.
//!
//! These macros are for runtime diagnostics. The resync CLI's --help text
//! stays plain so it remains readable and safe to copy from a terminal.

use std::fmt::Arguments;
use std::io::{self, Write};

use chrono::{Local, SecondsFormat};

pub fn stdout(args: Arguments<'_>) {
    let stdout = io::stdout();
    write_lines(stdout.lock(), args);
}

pub fn stderr(args: Arguments<'_>) {
    let stderr = io::stderr();
    write_lines(stderr.lock(), args);
}

fn write_lines(mut out: impl Write, args: Arguments<'_>) {
    let stamp = Local::now().to_rfc3339_opts(SecondsFormat::Millis, false);
    let _ = out.write_all(render(&stamp, &args.to_string()).as_bytes());
    let _ = out.flush();
}

fn render(stamp: &str, message: &str) -> String {
    let mut out = String::new();
    if message.is_empty() {
        out.push_str(stamp);
        out.push('\n');
        return out;
    }
    for line in message.lines() {
        out.push_str(stamp);
        out.push(' ');
        out.push_str(line);
        out.push('\n');
    }
    out
}

#[macro_export]
macro_rules! logln {
    ($($arg:tt)*) => {
        $crate::logging::stdout(::core::format_args!($($arg)*))
    };
}

#[macro_export]
macro_rules! elogln {
    ($($arg:tt)*) => {
        $crate::logging::stderr(::core::format_args!($($arg)*))
    };
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn prefixes_each_line_with_the_same_timestamp() {
        assert_eq!(
            render("2026-12-25T10:15:00.000-08:00", "first\nsecond"),
            "2026-12-25T10:15:00.000-08:00 first\n\
             2026-12-25T10:15:00.000-08:00 second\n"
        );
    }

    #[test]
    fn timestamp_is_rfc3339_with_an_offset() {
        let now = Local::now().to_rfc3339_opts(SecondsFormat::Millis, false);
        assert!(chrono::DateTime::parse_from_rfc3339(&now).is_ok(), "{now}");
    }

    #[test]
    fn empty_message_still_gets_a_timestamp() {
        assert_eq!(
            render("2026-12-25T10:15:00.000-08:00", ""),
            "2026-12-25T10:15:00.000-08:00\n"
        );
    }
}
