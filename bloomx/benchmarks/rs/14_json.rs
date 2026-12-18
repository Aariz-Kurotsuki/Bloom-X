// 14_json — build 10,000 JSON objects, parse, stringify, re-parse, checksum
//
// Rust has no JSON parser in its standard library, so this benchmark carries a
// small self-contained one (recursive-descent parse into a DOM, plus a
// serializer), the same role that stdlib JSON plays in the other languages.

use std::fmt::Write as _;

enum JVal {
    Null,
    Bool(bool),
    Num(f64),
    Str(String),
    Arr(Vec<JVal>),
    Obj(Vec<(String, JVal)>),
}

impl JVal {
    fn get(&self, key: &str) -> &JVal {
        if let JVal::Obj(members) = self {
            for (k, v) in members {
                if k == key {
                    return v;
                }
            }
        }
        &JVal::Null
    }
    fn as_f64(&self) -> f64 {
        match self {
            JVal::Num(x) => *x,
            _ => 0.0,
        }
    }
    fn as_arr(&self) -> &[JVal] {
        match self {
            JVal::Arr(a) => a,
            _ => &[],
        }
    }
}

struct Parser<'a> {
    s: &'a [u8],
    i: usize,
}

impl<'a> Parser<'a> {
    fn skip_ws(&mut self) {
        while self.i < self.s.len() && matches!(self.s[self.i], b' ' | b'\t' | b'\n' | b'\r') {
            self.i += 1;
        }
    }
    fn value(&mut self) -> JVal {
        self.skip_ws();
        match self.s.get(self.i).copied().unwrap_or(0) {
            b'{' => {
                self.i += 1;
                let mut members = Vec::new();
                self.skip_ws();
                if self.s.get(self.i) == Some(&b'}') {
                    self.i += 1;
                    return JVal::Obj(members);
                }
                loop {
                    self.skip_ws();
                    let key = self.string();
                    self.skip_ws();
                    if self.s.get(self.i) == Some(&b':') {
                        self.i += 1;
                    }
                    let val = self.value();
                    members.push((key, val));
                    self.skip_ws();
                    match self.s.get(self.i).copied() {
                        Some(b',') => self.i += 1,
                        Some(b'}') => {
                            self.i += 1;
                            break;
                        }
                        _ => break,
                    }
                }
                JVal::Obj(members)
            }
            b'[' => {
                self.i += 1;
                let mut items = Vec::new();
                self.skip_ws();
                if self.s.get(self.i) == Some(&b']') {
                    self.i += 1;
                    return JVal::Arr(items);
                }
                loop {
                    items.push(self.value());
                    self.skip_ws();
                    match self.s.get(self.i).copied() {
                        Some(b',') => self.i += 1,
                        Some(b']') => {
                            self.i += 1;
                            break;
                        }
                        _ => break,
                    }
                }
                JVal::Arr(items)
            }
            b'"' => JVal::Str(self.string()),
            b't' => {
                self.i += 4;
                JVal::Bool(true)
            }
            b'f' => {
                self.i += 5;
                JVal::Bool(false)
            }
            b'n' => {
                self.i += 4;
                JVal::Null
            }
            _ => {
                let start = self.i;
                while self.i < self.s.len()
                    && matches!(self.s[self.i], b'-' | b'+' | b'.' | b'e' | b'E' | b'0'..=b'9')
                {
                    self.i += 1;
                }
                let txt = std::str::from_utf8(&self.s[start..self.i]).unwrap_or("0");
                JVal::Num(txt.parse::<f64>().unwrap_or(0.0))
            }
        }
    }
    fn string(&mut self) -> String {
        let mut out = String::new();
        if self.s.get(self.i) == Some(&b'"') {
            self.i += 1;
        }
        while let Some(&c) = self.s.get(self.i) {
            self.i += 1;
            if c == b'"' {
                break;
            }
            if c == b'\\' {
                let e = self.s.get(self.i).copied().unwrap_or(b'"');
                self.i += 1;
                match e {
                    b'n' => out.push('\n'),
                    b't' => out.push('\t'),
                    b'r' => out.push('\r'),
                    other => out.push(other as char),
                }
            } else {
                out.push(c as char);
            }
        }
        out
    }
}

fn parse(text: &str) -> JVal {
    let mut p = Parser {
        s: text.as_bytes(),
        i: 0,
    };
    p.value()
}

fn write_json(v: &JVal, out: &mut String) {
    match v {
        JVal::Null => out.push_str("null"),
        JVal::Bool(b) => out.push_str(if *b { "true" } else { "false" }),
        JVal::Num(x) => {
            let _ = write!(out, "{}", x);
        }
        JVal::Str(s) => {
            out.push('"');
            for c in s.chars() {
                match c {
                    '"' => out.push_str("\\\""),
                    '\\' => out.push_str("\\\\"),
                    _ => out.push(c),
                }
            }
            out.push('"');
        }
        JVal::Arr(items) => {
            out.push('[');
            for (i, it) in items.iter().enumerate() {
                if i > 0 {
                    out.push(',');
                }
                write_json(it, out);
            }
            out.push(']');
        }
        JVal::Obj(members) => {
            out.push('{');
            for (i, (k, val)) in members.iter().enumerate() {
                if i > 0 {
                    out.push(',');
                }
                write_json(&JVal::Str(k.clone()), out);
                out.push(':');
                write_json(val, out);
            }
            out.push('}');
        }
    }
}

fn stringify(v: &JVal) -> String {
    let mut out = String::new();
    write_json(v, &mut out);
    out
}

fn main() {
    let n: usize = 10_000;
    let mut parts: Vec<String> = Vec::with_capacity(n);
    let mut i: usize = 0;
    while i < n {
        let item = format!(
            "{{\"id\":{},\"ok\":true,\"tags\":[\"alpha\",\"beta\"],\"score\":{}}}",
            i,
            i as f64 * 1.5
        );
        parts.push(item);
        i = i + 1;
    }
    let text = format!("[{}]", parts.join(","));
    let doc = parse(&text);
    let out = stringify(&doc);
    let doc2 = parse(&out);
    let mut sum_ids: i64 = 0;
    let mut sum_scores: f64 = 0.0;
    let mut k: usize = 0;
    while k < n {
        let item = &doc2.as_arr()[k];
        sum_ids = sum_ids + item.get("id").as_f64() as i64;
        sum_scores = sum_scores + item.get("score").as_f64();
        k = k + 1;
    }
    println!(
        "{} {} {} {}",
        doc.as_arr().len(),
        doc2.as_arr().len(),
        sum_ids,
        (sum_scores * 2.0) as i64
    );
}
