//! moh.ini: `name = value`, `#` starts a comment. The game's template lists every setting as a
//! commented line with its default, so a setting at its default is such a line again.

struct Line<'a> {
    active: bool,
    key: &'a str,
    value: String,
    comment: &'a str,
}

/// The same rules as runtime/moh_config.c.
fn parse(line: &str) -> Option<Line<'_>> {
    let s = line.trim();
    let (active, s) = match s.strip_prefix('#') {
        Some(rest) => (false, rest.trim_start()),
        None => (true, s),
    };
    let (key, rest) = s.split_once('=')?;
    let key = key.trim();
    if key.is_empty() || !key.bytes().all(|c| c.is_ascii_alphanumeric() || c == b'_') {
        return None;
    }
    if let Some(quoted) = rest.trim_start().strip_prefix('"') {
        if let Some((value, comment)) = quoted.split_once('"') {
            return Some(Line { active, key, value: value.into(), comment: comment.trim() });
        }
    }
    let bytes = rest.as_bytes();
    let hash = (0..bytes.len()).find(|&i| bytes[i] == b'#' && (i == 0 || bytes[i - 1].is_ascii_whitespace()));
    let (value, comment) = rest.split_at(hash.unwrap_or(rest.len()));
    Some(Line { active, key, value: value.trim().into(), comment })
}

/// The text of a file that an editor may have saved in another encoding.
pub fn decode(b: &[u8]) -> String {
    if let Some(rest) = b.strip_prefix(&[0xFF, 0xFE]) {
        let units: Vec<u16> = rest.chunks_exact(2).map(|c| u16::from_le_bytes([c[0], c[1]])).collect();
        return String::from_utf16_lossy(&units);
    }
    String::from_utf8_lossy(b).trim_start_matches('\u{feff}').to_string()
}

/// Every setting of the game's template with its default, in order.
pub fn defaults(template: &str) -> Vec<(String, String)> {
    template.lines().filter_map(parse).map(|l| (l.key.into(), l.value)).collect()
}

/// The settings that are set. The game takes the first line of a name.
pub fn values(text: &str) -> Vec<(String, String)> {
    let mut out: Vec<(String, String)> = Vec::new();
    for l in text.lines().filter_map(parse).filter(|l| l.active) {
        let key = l.key.to_ascii_lowercase();
        if !out.iter().any(|(k, _)| *k == key) {
            out.push((key, l.value));
        }
    }
    out
}

/// Sets a value, or puts the default back (`value` = None). Every other line stays as it is.
pub fn set(text: &str, key: &str, value: Option<&str>, default: &str) -> String {
    let newline = if text.contains("\r\n") { "\r\n" } else { "\n" };
    let is = |l: &str, active: bool| parse(l).is_some_and(|p| p.active == active && p.key.eq_ignore_ascii_case(key));
    let mut lines: Vec<String> = text.lines().map(String::from).collect();
    let at = lines.iter().position(|l| is(l, true)).or_else(|| lines.iter().position(|l| is(l, false)));
    let comment = at.and_then(|i| parse(&lines[i]).map(|p| p.comment.to_string())).unwrap_or_default();
    let setting = match value {
        Some(v) if v.contains('#') || v.contains(' ') => format!("{key} = \"{v}\""),
        Some(v) => format!("{key} = {v}"),
        None => format!("# {key} = {default}"),
    };
    let new = if comment.is_empty() { setting.trim_end().to_string() } else { format!("{setting:<25} {comment}") };
    match at {
        Some(i) => {
            lines[i] = new;
            let mut n = 0;
            lines.retain(|l| {
                n += 1;
                n - 1 == i || !is(l, true)
            });
        }
        None if value.is_some() => lines.push(new),
        None => {}
    }
    lines.join(newline) + newline
}

#[cfg(test)]
mod tests {
    use super::*;
    const T: &str = "# Take the # away from a line.\r\n# iso =                   # your disc\r\n# scale = window          # sharp, or 1 to 8 times\r\n#                         # the weapon, 0 = no\r\n# bind_crouch = c, ctrl\r\n";

    #[test]
    fn template() {
        let d = defaults(T);
        assert_eq!(d, [("iso".into(), "".into()), ("scale".into(), "window".into()), ("bind_crouch".into(), "c, ctrl".into())]
            as [(String, String); 3]);
        assert!(values(T).is_empty());
    }

    #[test]
    fn set_and_back() {
        let a = set(T, "scale", Some("3"), "window");
        assert_eq!(values(&a), [("scale".to_string(), "3".to_string())]);
        assert!(a.contains("# sharp, or 1 to 8 times\r\n"));
        assert_eq!(set(&a, "scale", None, "window"), T);
    }

    #[test]
    fn paths_and_lists() {
        let p = r"F:\a b\#1 日本\MoH (USA).iso";
        let a = set(T, "iso", Some(p), "");
        assert_eq!(values(&a)[0].1, p);
        let q = r"G:\x.iso";
        let b = set(&a, "iso", Some(q), "");
        assert_eq!(values(&b)[0].1, q);
        assert!(b.contains("# your disc"));
        assert_eq!(values(&set(T, "bind_crouch", Some("c, x"), "")), [("bind_crouch".to_string(), "c, x".to_string())]);
    }

    #[test]
    fn encodings() {
        let utf16: Vec<u8> = [0xFFu8, 0xFE].into_iter().chain("fps = 60".encode_utf16().flat_map(u16::to_le_bytes)).collect();
        assert_eq!(decode(&utf16), "fps = 60");
        assert_eq!(decode(b"\xEF\xBB\xBFfps = 60"), "fps = 60");
        assert_eq!(values(&decode(b"# \xFC\nfps = 60")).len(), 1);
    }

    #[test]
    fn doubles_and_new() {
        let a = set("x = 1\nX = 2\ny = 3\n", "x", Some("5"), "");
        assert_eq!(a, "x = 5\ny = 3\n");
        assert_eq!(set("", "z", Some("1"), ""), "z = 1\n");
    }
}
