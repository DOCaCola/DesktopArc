// SPDX-License-Identifier: MPL-2.0

//! The Windows CF_HTML clipboard format, "HTML Format".
//!
//! CF_HTML wraps HTML in a header of byte offsets into the UTF-8 data.
//! DesktopArc sends plain HTML, so Windows hosts and clients convert in both
//! directions here.

const START_MARKER: &str = "<!--StartFragment-->";
const END_MARKER: &str = "<!--EndFragment-->";

/// Wraps an HTML fragment in a CF_HTML document.
pub fn to_cf_html(fragment: &str) -> Vec<u8> {
    // Offsets are written with ten digits so the header has a fixed length.
    let header_template = "Version:0.9\r\nStartHTML:0000000000\r\nEndHTML:0000000000\r\nStartFragment:0000000000\r\nEndFragment:0000000000\r\n";
    let prefix = format!("<html><body>\r\n{START_MARKER}");
    let suffix = format!("{END_MARKER}\r\n</body></html>");
    let start_html = header_template.len();
    let start_fragment = start_html + prefix.len();
    let end_fragment = start_fragment + fragment.len();
    let end_html = end_fragment + suffix.len();
    let header = format!(
        "Version:0.9\r\nStartHTML:{start_html:010}\r\nEndHTML:{end_html:010}\r\nStartFragment:{start_fragment:010}\r\nEndFragment:{end_fragment:010}\r\n"
    );
    let mut document = Vec::with_capacity(end_html);
    document.extend_from_slice(header.as_bytes());
    document.extend_from_slice(prefix.as_bytes());
    document.extend_from_slice(fragment.as_bytes());
    document.extend_from_slice(suffix.as_bytes());
    document
}

/// Extracts the fragment from a CF_HTML document. Returns `None` when the
/// header is missing or its offsets fall outside the data.
pub fn from_cf_html(document: &[u8]) -> Option<String> {
    let header_end = document.iter().position(|&byte| byte == b'<').unwrap_or(document.len());
    let header = std::str::from_utf8(&document[..header_end]).ok()?;
    let offset = |name: &str| -> Option<usize> {
        header
            .lines()
            .find_map(|line| line.strip_prefix(name)?.strip_prefix(':'))
            .and_then(|value| value.trim().parse::<i64>().ok())
            .filter(|value| *value >= 0)
            .map(|value| value as usize)
    };
    let (start, end) = match (offset("StartFragment"), offset("EndFragment")) {
        (Some(start), Some(end)) => (start, end),
        _ => (offset("StartHTML")?, offset("EndHTML")?),
    };
    if start > end || end > document.len() {
        return None;
    }
    Some(String::from_utf8_lossy(&document[start..end]).into_owned())
}

#[cfg(test)]
mod tests {
    use super::*;

    fn header_offset(document: &[u8], name: &str) -> usize {
        let text = String::from_utf8_lossy(document);
        let line = text.lines().find(|line| line.starts_with(name)).expect("header line");
        line[name.len() + 1..].parse().expect("ten digits")
    }

    #[test]
    fn offsets_count_bytes_of_multi_byte_characters() {
        let fragment = "<p>Grüße, 日本語, emoji 🎉</p>";
        let document = to_cf_html(fragment);
        let start = header_offset(&document, "StartFragment");
        let end = header_offset(&document, "EndFragment");
        assert_eq!(&document[start..end], fragment.as_bytes());
        assert_eq!(header_offset(&document, "EndHTML"), document.len());
        let start_html = header_offset(&document, "StartHTML");
        assert!(document[start_html..].starts_with(b"<html>"));
        assert_eq!(from_cf_html(&document).as_deref(), Some(fragment));
    }

    #[test]
    fn document_without_fragment_markers_falls_back_to_the_html_range() {
        let body = "<b>Ünïcödé</b>";
        let header_len = "Version:0.9\r\nStartHTML:0000000000\r\nEndHTML:0000000000\r\n".len();
        let header =
            format!("Version:0.9\r\nStartHTML:{header_len:010}\r\nEndHTML:{:010}\r\n", header_len + body.len());
        let document = [header.as_bytes(), body.as_bytes()].concat();
        assert_eq!(from_cf_html(&document).as_deref(), Some(body));
    }

    #[test]
    fn a_fragment_cut_short_is_rejected() {
        let mut document = to_cf_html("<i>x</i>");
        let end_fragment = header_offset(&document, "EndFragment");
        document.truncate(end_fragment - 1);
        assert_eq!(from_cf_html(&document), None);
    }
}
