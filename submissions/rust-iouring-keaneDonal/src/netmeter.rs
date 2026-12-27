//! Opt-in per-thread CPU timers. No request data or addresses are recorded.
use std::io;

#[derive(Default)]
pub struct Meter {
    pub passes: u64,
    pub nonempty: u64,
    pub sqes: u64,
    pub cqes: u64,
    pub collect: u64,
    pub commits: u64,
    pub publish: u64,
    pub submit: u64,
    pub drive: u64,
}

// Reading CPU time excludes time blocked in the kernel or off the CPU.
pub fn cpu() -> io::Result<u64> {
    let mut ts = libc::timespec { tv_sec: 0, tv_nsec: 0 };
    if unsafe { libc::clock_gettime(libc::CLOCK_THREAD_CPUTIME_ID, &mut ts) } != 0 {
        return Err(io::Error::last_os_error());
    }
    Ok(ts.tv_sec as u64 * 1_000_000_000 + ts.tv_nsec as u64)
}

// /proc/net is scoped to the isolated network namespace. The totals cover
// both ends of all loopback connections. Match column names, never offsets.
fn fields<const N: usize>(text: &str, section: &str, names: [&str; N]) -> io::Result<[u64; N]> {
    let mut matching = text.lines().map(str::split_ascii_whitespace)
        .filter_map(|mut row| (row.next() == Some(section)).then_some(row));
    let bad = || io::Error::new(io::ErrorKind::InvalidData, "missing TCP counter");
    let keys = matching.next().ok_or_else(bad)?;
    let mut values = matching.next().ok_or_else(bad)?;
    let mut result = [None; N];
    for key in keys {
        let v = values.next().ok_or_else(bad)?;
        if let Some(i) = names.iter().position(|&n| n == key) {
            if result[i].is_some() { return Err(bad()); }
            result[i] = Some(v.parse::<u64>().map_err(|_| bad())?);
        }
    }
    if values.next().is_some() || result.contains(&None) { return Err(bad()); }
    Ok(result.map(Option::unwrap))
}

impl Meter {
    pub fn report(&self, served: usize, split: bool) -> io::Result<()> {
        let [sent, retrans] = fields(&std::fs::read_to_string("/proc/net/snmp")?,
            "Tcp:", ["OutSegs", "RetransSegs"])?;
        let [delayed, drops, overflows, data, keepalive] = fields(
            &std::fs::read_to_string("/proc/net/netstat")?, "TcpExt:",
            ["DelayedACKs", "TCPBacklogDrop", "ListenOverflows", "TCPOrigDataSent", "TCPKeepAlive"])?;
        let thread = cpu()?;
        eprintln!(concat!("NET {{\"split\":{},\"served\":{},\"thread_ns\":{},\"passes\":{},",
            "\"nonempty\":{},\"sqes\":{},\"cqes\":{},\"collect_ns\":{},\"commit_ns\":{},",
            "\"submit_ns\":{},\"drive_ns\":{},\"out_segs\":{},\"retrans\":{},",
            "\"delayed\":{},\"drops\":{},\"overflows\":{},\"data\":{},\"keepalive\":{}}}"),
            split, served, thread, self.passes, self.nonempty, self.sqes, self.cqes,
            self.collect, self.commits, self.submit, self.drive, sent, retrans, delayed, drops, overflows,
            data, keepalive);
        Ok(())
    }
}

#[test]
fn tcp_names_are_scoped_and_required() {
    let text = "Ip: A B\nIp: 5 6\nTcp: B MaxConn A\nTcp: 4 -1 9\n";
    assert_eq!(fields(text, "Tcp:", ["A", "B"]).unwrap(), [9, 4]);
    assert!(fields(text, "Tcp:", ["C"]).is_err());
    assert!(fields("Tcp: A B\nTcp: 2", "Tcp:", ["A"]).is_err());
    assert!(fields("Tcp: A A\nTcp: 2 3", "Tcp:", ["A"]).is_err());
}
