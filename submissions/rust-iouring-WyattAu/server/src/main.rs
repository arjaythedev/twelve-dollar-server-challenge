//! The $12 Server Challenge submission binary.
//! Config comes only from env (SPEC.md): SQLITE_PATH, JWT_SECRET, HOST, PORT.

// allocator A/B (C10): --features mimalloc swaps the global allocator
#[cfg(feature = "mimalloc")]
#[global_allocator]
static GLOBAL: mimalloc::MiMalloc = mimalloc::MiMalloc;

pub mod config;
pub mod shim_reader;
pub mod handlers;
pub mod jwt;
pub mod router;
pub mod loop_;
pub mod store;

fn main() {
    // Raise RLIMIT_NOFILE to the hard limit: the direct-descriptor
    // table is sized against the soft limit (the kernel bounds the
    // sparse registration by it on some versions), and a soft 65k
    // caps the keep-alive connection count below the 300k tier. The
    // challenge's install.sh runs as root, so the hard limit (typically
    // 524k+) is reachable; non-root setups keep the soft limit.
    unsafe {
        let mut rl = libc::rlimit { rlim_cur: 0, rlim_max: 0 };
        if libc::getrlimit(libc::RLIMIT_NOFILE, &mut rl) == 0 && rl.rlim_cur < rl.rlim_max {
            rl.rlim_cur = rl.rlim_max;
            libc::setrlimit(libc::RLIMIT_NOFILE, &rl);
        }
    }
    let cfg = config::Config::from_env().unwrap_or_else(|e| {
        eprintln!("config: {e}");
        std::process::exit(2);
    });
    let mut server = loop_::Server::new(cfg.clone()).unwrap_or_else(|e| {
        eprintln!("server init: {e}");
        std::process::exit(1);
    });
    eprintln!(
        "feed-server: sqlite={} listening on {}:{}",
        cfg.sqlite_path, cfg.host, cfg.port
    );
    if let Err(e) = server.run() {
        eprintln!("event loop failed: {e}");
        std::process::exit(1);
    }
}
