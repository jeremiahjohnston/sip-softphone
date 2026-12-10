//! Checks that a failed registration is retried, against a fake registrar on
//! a local UDP socket. No PBX or sound device needed.
//!
//!   cargo run -p sipcore --example reg_retry
//!
//! The registrar answers 400 twice (a code pjsua would give up on), then 200.
//! The phone must come back by itself, about 5s and then 15s apart. Then a
//! 403 must schedule the slow five-minute retry instead.

use sipcore::{Account, SipEvent, Transport};
use std::net::UdpSocket;
use std::sync::mpsc;
use std::time::{Duration, Instant};

/// Answers each REGISTER with the next code from `codes`; sends the time of
/// each one it saw.
fn registrar(sock: UdpSocket, codes: Vec<u16>, seen: mpsc::Sender<Instant>) {
    let mut buf = [0u8; 4096];
    let mut i = 0;
    while let Ok((n, from)) = sock.recv_from(&mut buf) {
        let req = String::from_utf8_lossy(&buf[..n]).into_owned();
        if !req.starts_with("REGISTER ") {
            continue;
        }
        let code = codes[i.min(codes.len() - 1)];
        i += 1;
        let _ = seen.send(Instant::now());
        let mut resp = format!(
            "SIP/2.0 {code} {}\r\n",
            if code == 200 { "OK" } else if code == 403 { "Forbidden" } else { "Bad Request" }
        );
        for line in req.lines() {
            let lower = line.to_ascii_lowercase();
            if lower.starts_with("via:") || lower.starts_with("from:") || lower.starts_with("call-id:")
                || lower.starts_with("cseq:")
            {
                resp.push_str(line);
                resp.push_str("\r\n");
            } else if lower.starts_with("to:") {
                resp.push_str(line);
                resp.push_str(";tag=fake\r\n");
            } else if lower.starts_with("contact:") && code == 200 {
                resp.push_str(line);
                resp.push_str(";expires=300\r\n");
            }
        }
        resp.push_str("Content-Length: 0\r\n\r\n");
        let _ = sock.send_to(resp.as_bytes(), from);
    }
}

fn account(port: u16) -> Account {
    Account {
        server: "127.0.0.1".into(),
        port,
        transport: Transport::Udp,
        user: "1001".into(),
        auth_user: String::new(),
        password: "secret".into(),
        display_name: String::new(),
    }
}

fn main() {
    let (ev_tx, ev_rx) = mpsc::channel::<SipEvent>();
    sipcore::start(move |ev| drop(ev_tx.send(ev)), 4).expect("start");
    sipcore::use_null_audio().expect("null audio");

    // 400, 400, 200: two of our own retries, then registered.
    let sock = UdpSocket::bind("127.0.0.1:0").unwrap();
    let port = sock.local_addr().unwrap().port();
    let (seen_tx, seen) = mpsc::channel();
    std::thread::spawn(move || registrar(sock, vec![400, 400, 200], seen_tx));
    sipcore::set_account(&account(port)).expect("set account");

    let t0 = seen.recv_timeout(Duration::from_secs(5)).expect("no first REGISTER");
    let t1 = seen.recv_timeout(Duration::from_secs(12)).expect("400 was not retried");
    let t2 = seen.recv_timeout(Duration::from_secs(22)).expect("second 400 was not retried");
    let (d1, d2) = (t1 - t0, t2 - t1);
    println!("retries after {:.1}s and {:.1}s", d1.as_secs_f32(), d2.as_secs_f32());
    assert!(d1 >= Duration::from_secs(5) && d1 < Duration::from_secs(9), "first retry {d1:?}");
    assert!(d2 >= Duration::from_secs(15) && d2 < Duration::from_secs(19), "second retry {d2:?}");

    let deadline = Instant::now() + Duration::from_secs(5);
    let mut registered = false;
    while let Ok(ev) = ev_rx.recv_timeout(deadline.saturating_duration_since(Instant::now())) {
        if let SipEvent::Registration { registered: true, .. } = ev {
            registered = true;
            break;
        }
    }
    assert!(registered, "never registered after the 200");
    assert!(seen.recv_timeout(Duration::from_secs(8)).is_err(), "kept retrying after a 200");
    println!("recovered from 400s");

    // 403: retried, but only after five minutes.
    let sock = UdpSocket::bind("127.0.0.1:0").unwrap();
    let port = sock.local_addr().unwrap().port();
    let (seen_tx, seen) = mpsc::channel();
    std::thread::spawn(move || registrar(sock, vec![403], seen_tx));
    while ev_rx.try_recv().is_ok() {}
    sipcore::set_account(&account(port)).expect("set account");
    seen.recv_timeout(Duration::from_secs(5)).expect("no REGISTER");
    let deadline = Instant::now() + Duration::from_secs(5);
    let mut scheduled = None;
    while let Ok(ev) = ev_rx.recv_timeout(deadline.saturating_duration_since(Instant::now())) {
        if let SipEvent::Log { line, .. } = ev {
            if line.contains("Registration failed (403), retrying in") {
                scheduled = Some(line);
                break;
            }
        }
    }
    let line = scheduled.expect("403 retry was not scheduled");
    println!("{}", line.trim());
    assert!(["300.", "301.", "302."].iter().any(|s| line.contains(&format!("retrying in {s}"))), "{line}");
    assert!(seen.recv_timeout(Duration::from_secs(10)).is_err(), "403 retried too soon");

    // Removing the account cancels the pending retry (nothing to observe
    // without waiting five minutes; just make sure it doesn't blow up).
    sipcore::remove_account().expect("remove account");
    sipcore::shutdown();
    println!("ok");
}
