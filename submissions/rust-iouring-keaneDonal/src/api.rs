//! Parse one framed request into an owned job. No socket or database access.
use base64::{engine::general_purpose::URL_SAFE_NO_PAD as URL, Engine};
use hmac::{Hmac, Mac};
use serde_json::Value;
use sha2::Sha256;
use std::time::{SystemTime, UNIX_EPOCH};

pub const MAX_FRAME: usize = 32768;

#[derive(Debug)]
pub enum Job {
    Health,
    Feed,
    Item(i64),
    Create(i64, String, String),
    Like(i64, i64),
    Reject(u16, &'static str),
}

impl Job {
    pub fn write_cost(&self) -> Option<usize> {
        match self {
            Self::Create(_, author, text) => Some(64 + author.len() + text.len()),
            Self::Like(..) => Some(32),
            _ => None,
        }
    }
}

pub struct Frame {
    pub job: Job,
    pub close: bool,
    pub used: usize,
}

fn positive(value: &str) -> Option<i64> {
    let mut n = 0i64;
    for byte in value.bytes() {
        let digit = byte.wrapping_sub(b'0');
        if digit > 9 { return None; }
        n = n.checked_mul(10)?.checked_add(i64::from(digit))?;
    }
    (n > 0).then_some(n)
}

fn token_part(encoded: &str) -> Option<Value> {
    // Keep ordinary tokens on the stack during base64 decoding. Preserve
    // the same grammar, error mapping and frame limit for larger claims.
    if encoded.len() <= 512 {
        let mut bytes = [0; 384];
        let n = URL.decode_slice(encoded, &mut bytes).ok()?;
        serde_json::from_slice(&bytes[..n]).ok()
    } else {
        serde_json::from_slice(&URL.decode(encoded).ok()?).ok()
    }
}

fn authenticate(auth: Option<&[u8]>, secret: &[u8]) -> Result<(i64, String), Job> {
    let invalid = || Job::Reject(401, "invalid or expired token");
    let payload = || Job::Reject(401, "invalid token payload");
    let jwt = auth
        .and_then(|s| s.strip_prefix(b"Bearer "))
        .ok_or(Job::Reject(401, "missing bearer token"))?;
    let token = std::str::from_utf8(jwt).map_err(|_| invalid())?;
    let (signed, sig) = token.rsplit_once('.').ok_or_else(invalid)?;
    let (header, claims) = signed.split_once('.').ok_or_else(invalid)?;
    if token_part(header).ok_or_else(invalid)?["alg"] != "HS256" {
        return Err(invalid());
    }
    let mut mac = Hmac::<Sha256>::new_from_slice(secret).map_err(|_| invalid())?;
    mac.update(signed.as_bytes());
    let mut signature = [0; 33];
    let n = URL.decode_slice(sig, &mut signature).map_err(|_| invalid())?;
    mac.verify_slice(&signature[..n]).map_err(|_| invalid())?;
    let mut data = token_part(claims).ok_or_else(invalid)?;
    let now = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map_err(|_| invalid())?
        .as_secs();
    if data["exp"].as_u64().ok_or_else(invalid)? <= now {
        return Err(invalid());
    }
    Ok((
        data["sub"]
            .as_str()
            .and_then(positive)
            .ok_or_else(payload)?,
        match data.get_mut("username").map(Value::take) {
            Some(Value::String(name)) => name,
            _ => return Err(payload()),
        },
    ))
}

fn route(
    method: &str,
    path: &str,
    auth: Option<&[u8]>,
    body: &[u8],
    key: &[u8],
) -> Result<Job, Job> {
    let segment = path.strip_prefix("/posts/");
    let invalid_id = || Job::Reject(400, "invalid post id");
    match (method, path) {
        ("GET", "/health") => Ok(Job::Health),
        ("GET", "/feed") => Ok(Job::Feed),
        ("GET", _) if segment.is_some_and(|s| !s.contains('/')) => Ok(Job::Item(
            positive(segment.unwrap()).ok_or_else(invalid_id)?,
        )),
        ("POST", "/posts") => {
            let (id, name) = authenticate(auth, key)?;
            let doc: Value = serde_json::from_slice(body)
                .map_err(|_| Job::Reject(400, "malformed JSON body"))?;
            let text = doc["body"].as_str().unwrap_or("").trim();
            if text.is_empty() {
                return Err(Job::Reject(400, "body is required"));
            }
            if text.chars().count() > 500 {
                return Err(Job::Reject(400, "body must be at most 500 characters"));
            }
            Ok(Job::Create(id, name, text.to_owned()))
        }
        ("POST", _)
            if segment
                .and_then(|s| s.strip_suffix("/like"))
                .is_some_and(|s| !s.contains('/')) =>
        {
            let (id, _) = authenticate(auth, key)?;
            let post = segment.unwrap().strip_suffix("/like").unwrap();
            Ok(Job::Like(id, positive(post).ok_or_else(invalid_id)?))
        }
        _ => Err(Job::Reject(404, "not found")),
    }
}

pub fn decode(bytes: &[u8], key: &[u8]) -> Result<Option<Frame>, ()> {
    // Let httparse initialize just the headers it actually parses.
    let mut headers = [std::mem::MaybeUninit::uninit(); 32];
    let mut req = httparse::Request::new(&mut []);
    let offset = match httparse::ParserConfig::default()
        .parse_request_with_uninit_headers(&mut req,bytes,&mut headers).map_err(|_| ())? {
        httparse::Status::Partial if bytes.len() < MAX_FRAME => return Ok(None),
        httparse::Status::Partial => return Err(()),
        httparse::Status::Complete(n) => n,
    };
    let mut length = None;
    let mut auth = None;
    let mut close = req.version != Some(1);
    for h in req.headers.iter() {
        if h.name.eq_ignore_ascii_case("Content-Length") {
            if length.is_some() || !h.value.iter().all(u8::is_ascii_digit) {
                return Err(());
            }
            length = Some(
                std::str::from_utf8(h.value)
                    .map_err(|_| ())?
                    .parse::<usize>()
                    .map_err(|_| ())?,
            );
        } else if h.name.eq_ignore_ascii_case("Transfer-Encoding") {
            return Err(());
        } else if h.name.eq_ignore_ascii_case("Authorization") {
            if auth.replace(h.value).is_some() {
                return Err(());
            }
        } else if h.name.eq_ignore_ascii_case("Connection")
            && h.value.eq_ignore_ascii_case(b"close")
        {
            close = true;
        }
    }
    let used = offset
        .checked_add(length.unwrap_or(0))
        .filter(|n| *n <= MAX_FRAME)
        .ok_or(())?;
    if bytes.len() < used {
        return Ok(None);
    }
    let job = route(
        req.method.ok_or(())?,
        req.path.ok_or(())?,
        auth,
        &bytes[offset..used],
        key,
    )
    .unwrap_or_else(|reject| reject);
    Ok(Some(Frame { job, close, used }))
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn ids_and_token_boundaries() {
        assert_eq!(positive("0001"), Some(1));
        assert_eq!(positive("9223372036854775807"), Some(i64::MAX));
        for s in ["", "+1", "-1", "0", "é", "9223372036854775808", "00001a"] {
            assert_eq!(positive(s), None);
        }
        for len in [381, 382, 383, 384, 385, 386, 1024] {
            let json = format!("\"{}\"", "x".repeat(len - 2));
            let encoded = URL.encode(json.as_bytes());
            assert_eq!(token_part(&encoded), serde_json::from_str::<Value>(&json).ok());
            assert!(token_part(&format!("{encoded}=")).is_none());
        }
    }
    #[test]
    fn header_limit_and_pipeline_boundaries() {
        let next="GET /posts/3 HTTP/1.1\r\nConnection: close\r\n\r\n";
        for n in [0,1,31,32,33] {
            let first=format!("GET /feed HTTP/1.1\r\n{}\r\n","x: v\r\n".repeat(n));
            let joined=format!("{first}{next}");
            let result=decode(joined.as_bytes(),b"key");
            if n==33 { assert!(result.is_err()); continue; }
            let f=result.unwrap().unwrap();
            assert!(!f.close && matches!(f.job,Job::Feed));
            assert_eq!(f.used,first.len());
            let second=decode(&joined.as_bytes()[f.used..],b"key").unwrap().unwrap();
            assert!(second.close && matches!(second.job,Job::Item(3)));
        }
    }
    #[test]
    fn framing() {
        let input =
            b"POST /posts HTTP/1.1\r\nContent-Length: 2\r\n\r\n{}GET /feed HTTP/1.1\r\n\r\n";
        let f = decode(input, b"example").unwrap().unwrap();
        for n in 0..f.used {
            assert!(decode(&input[..n], b"example").unwrap().is_none());
        }
        assert!(matches!(f.job, Job::Reject(401, _)));
        assert!(matches!(
            decode(&input[f.used..], b"").unwrap().unwrap().job,
            Job::Feed
        ));
        for h in [
            "Content-Length: 1\r\nContent-Length: 2",
            "Transfer-Encoding: chunked",
            "Content-Length: 9999999",
        ] {
            assert!(decode(format!("GET /feed HTTP/1.1\r\n{h}\r\n\r\n").as_bytes(), b"").is_err());
        }
    }
}
