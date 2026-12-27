//! Request-local feed variants. The only shared state is SQL text.
use super::{body, field, latest, post, TAIL};
use rusqlite::functions::{Aggregate, Context, FunctionFlags};
use rusqlite::{Connection, Error, Result};
use std::sync::OnceLock;

const N: usize = 20;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(super) enum Reader {
    Scalar,
    Vector,
    Aggregate,
    Both,
}

impl Reader {
    pub fn page(self, db: &Connection) -> Result<Option<Vec<u8>>> {
        match self {
            Self::Scalar => latest(db),
            Self::Vector => vector_page(db),
            Self::Aggregate => aggregate_page(db, false),
            Self::Both => aggregate_page(db, true),
        }
    }
}

struct Entry<'a> {
    id: i64,
    text: &'a str,
    time: &'a str,
    author: &'a str,
    likes: i64,
    rank20: Option<i64>,
}

trait Collect: Default {
    fn push(&mut self, e: Entry<'_>);
    fn finish(self) -> Option<Vec<u8>>;
}

// The scalar aggregate emits JSON during xStep. Return NULL to request the
// ordered SQL fallback if the actual input sequence cannot certify the page.
#[derive(Default)]
struct Stream {
    output: Vec<u8>,
    last: [u8; 24],
    id: i64,
    len: usize,
    invalid: bool,
}

impl Collect for Stream {
    fn push(&mut self, e: Entry<'_>) {
        if self.invalid { return; }
        if e.time.len() != 24 || self.len >= N ||
            (self.len > 0 && (e.id >= self.id || e.time.as_bytes() > self.last.as_slice())) ||
            (self.len == N - 1 && e.rank20 != Some(e.id)) {
            self.invalid = true;
            return;
        }
        if self.len == 0 {
            self.output = begin();
        } else {
            self.output.push(b',');
        }
        self.id = e.id;
        self.last.copy_from_slice(e.time.as_bytes());
        self.len += 1;
        post(&mut self.output, e.id, e.text, e.time, e.author, e.likes);
    }

    fn finish(mut self) -> Option<Vec<u8>> {
        if self.invalid { return None; }
        if self.len == 0 { self.output = begin(); }
        self.output.extend_from_slice(b"]}");
        Some(self.output)
    }
}

fn begin() -> Vec<u8> {
    let mut output = body(5000);
    output.extend_from_slice(b"{\"posts\":[");
    output
}

// Contiguous columns plus a single string arena. SQLite's borrowed text
// expires on the next step. No pointers to its pages survive a callback.
#[derive(Default)]
struct Batch {
    ids: [i64; N],
    likes: [i64; N],
    stamps: [[u64; N]; 3],
    bounds: [[usize; 3]; N],
    text: String,
    len: usize,
    invalid: bool,
}

fn scalar_order(keys: &[[u64; N]; 3], start: usize, n: usize) -> bool {
    let stamp = |i: usize| (keys[0][i], keys[1][i], keys[2][i]);
    (start..n.saturating_sub(1)).all(|i| stamp(i) >= stamp(i + 1))
}

fn ordered(keys: &[[u64; N]; 3], n: usize) -> bool {
    #[cfg(all(target_arch = "aarch64", target_feature = "neon"))]
    {
        use std::arch::aarch64::*;
        // SAFETY: NEON is enabled at compile time. Every two-lane load ends
        // at i+2 or earlier, strictly below n <= N. Unaligned loads are valid.
        assert!(n <= N);
        unsafe {
            let mut bad = vdupq_n_u64(0);
            let mut i = 0;
            while i + 2 < n {
                let mut equal = vdupq_n_u64(u64::MAX);
                for column in keys {
                    let left = vld1q_u64(column.as_ptr().add(i));
                    let right = vld1q_u64(column.as_ptr().add(i + 1));
                    bad = vorrq_u64(bad, vandq_u64(equal, vcgtq_u64(right, left)));
                    equal = vandq_u64(equal, vceqq_u64(left, right));
                }
                i += 2;
            }
            vmaxvq_u32(vreinterpretq_u32_u64(bad)) == 0 && scalar_order(keys, i, n)
        }
    }
    #[cfg(not(all(target_arch = "aarch64", target_feature = "neon")))]
    scalar_order(keys, 0, n)
}

impl Collect for Batch {
    fn push(&mut self, e: Entry<'_>) {
        let i = self.len;
        if self.invalid { return; }
        if i >= N || e.time.len() != 24 || (i > 0 && self.ids[i-1] <= e.id) ||
            (i == N-1 && e.rank20 != Some(e.id)) {
            self.invalid = true;
            return;
        }
        if i == 0 { self.text.reserve(4096); }
        self.ids[i] = e.id;
        self.likes[i] = e.likes;
        for (col, bytes) in self.stamps.iter_mut().zip(e.time.as_bytes().chunks_exact(8)) {
            col[i] = u64::from_be_bytes(bytes.try_into().unwrap());
        }
        let start = self.text.len();
        self.text.push_str(e.text);
        let stamp = self.text.len();
        self.text.push_str(e.time);
        self.text.push_str(e.author);
        self.bounds[i] = [start, stamp, self.text.len()];
        self.len += 1;
    }

    fn finish(self) -> Option<Vec<u8>> {
        if self.invalid || !ordered(&self.stamps, self.len) { return None; }
        let mut output = begin();
        for i in 0..self.len {
            if i != 0 { output.push(b','); }
            let [start, stamp, end] = self.bounds[i];
            post(&mut output, self.ids[i], &self.text[start..stamp],
                 &self.text[stamp..stamp+24], &self.text[stamp+24..end], self.likes[i]);
        }
        output.extend_from_slice(b"]}");
        Some(output)
    }
}

fn vector_page(db: &Connection) -> Result<Option<Vec<u8>>> {
    let mut stmt = db.prepare_cached(TAIL)?;
    let mut rows = stmt.query([])?;
    let mut batch = Batch::default();
    while let Some(row) = rows.next()? {
        batch.push(Entry {
            id: row.get(0)?, text: field(row, 1)?, time: field(row, 2)?,
            author: field(row, 3)?, likes: row.get(4)?,
            rank20: if batch.len == N-1 { row.get(5)? } else { None },
        });
    }
    Ok(batch.finish())
}

struct Page;

fn text<'a>(ctx: &'a Context<'_>, i: usize) -> Result<&'a str> {
    ctx.get_raw(i).as_str().map_err(|_| Error::InvalidQuery)
}

impl<C: Collect + std::panic::RefUnwindSafe + std::panic::UnwindSafe>
    Aggregate<C, Option<Vec<u8>>> for Page
{
    fn init(&self, _: &mut Context<'_>) -> Result<C> { Ok(C::default()) }

    fn step(&self, ctx: &mut Context<'_>, state: &mut C) -> Result<()> {
        state.push(Entry {
            id: ctx.get(0)?, text: text(ctx, 1)?, time: text(ctx, 2)?,
            author: text(ctx, 3)?, likes: ctx.get(4)?, rank20: ctx.get(5)?,
        });
        Ok(())
    }

    fn finalize(&self, _: &mut Context<'_>, state: Option<C>) -> Result<Option<Vec<u8>>> {
        Ok(state.unwrap_or_default().finish())
    }
}

pub(super) fn register(db: &Connection) -> Result<()> {
    let flags = FunctionFlags::SQLITE_UTF8 | FunctionFlags::SQLITE_DIRECTONLY;
    db.create_aggregate_function::<Stream, _, _, _>("stream_page", 6, flags, Page)?;
    db.create_aggregate_function::<Batch, _, _, _>("batch_page", 6, flags, Page)?;
    Ok(())
}

fn aggregate_page(db: &Connection, vector: bool) -> Result<Option<Vec<u8>>> {
    static QUERIES: [OnceLock<String>; 2] = [OnceLock::new(), OnceLock::new()];
    let sql = QUERIES[usize::from(vector)].get_or_init(|| {
        let name = if vector { "batch_page" } else { "stream_page" };
        format!("WITH input(id,body,ts,author,likes,cutoff) AS ({TAIL})
                 SELECT {name}(id,body,ts,author,likes,cutoff) FROM input")
    });
    let mut stmt = db.prepare_cached(sql)?;
    let mut rows = stmt.query([])?;
    let row = rows.next()?.ok_or(Error::QueryReturnedNoRows)?;
    let value = row.get(0)?;
    if rows.next()?.is_some() { return Err(Error::InvalidQuery); }
    Ok(value)
}


#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn ordering_covers_each_column_and_tail() {
        for n in 0..=N {
            let mut keys = [[1u64; N]; 3];
            assert!(ordered(&keys, n));
            for col in 0..3 {
                for i in 1..n {
                    keys[col][i] = 2;
                    assert!(!ordered(&keys, n), "{col} {i} {n}");
                    keys[col][i] = 1;
                }
            }
            for i in 0..n {
                keys[0][i] = (n - i) as u64;
                keys[1][i] = i as u64;
            }
            assert!(ordered(&keys, n));
        }
    }
}
