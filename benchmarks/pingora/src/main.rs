use async_trait::async_trait;
use pingora::prelude::*;
use pingora::server::configuration::ServerConf;
use std::sync::atomic::{AtomicUsize, Ordering};

struct RoundRobin {
    peers: [HttpPeer; 2],
    next: AtomicUsize,
    check_site: bool,
}

#[async_trait]
impl ProxyHttp for RoundRobin {
    type CTX = ();
    fn new_ctx(&self) {}

    async fn request_filter(&self, session: &mut Session, _: &mut ()) -> Result<bool> {
        if !self.check_site {
            return Ok(false);
        }
        let req = session.req_header();
        let host = req
            .headers
            .get("host")
            .map(|h| h.as_bytes())
            .unwrap_or_default();
        if !host.eq_ignore_ascii_case(b"localhost") || !req.uri.path().starts_with('/') {
            session.respond_error(404).await?;
            return Ok(true);
        }
        Ok(false)
    }

    async fn upstream_peer(&self, _: &mut Session, _: &mut ()) -> Result<Box<HttpPeer>> {
        let index = self.next.fetch_add(1, Ordering::Relaxed) % 2;
        Ok(Box::new(self.peers[index].clone()))
    }
}

fn main() {
    let args: Vec<u16> = std::env::args()
        .skip(1)
        .map(|s| s.parse().unwrap())
        .collect();
    let (listen, workers, first, second, check_site) = match args[..] {
        [a, b, c, d] => (a, b, c, d, true),
        [a, b, c, d, 0] => (a, b, c, d, false),
        _ => panic!("usage: pingora-peer PORT WORKERS ORIGIN_PORT_1 ORIGIN_PORT_2 [0]"),
    };
    let proxy = RoundRobin {
        peers: [first, second].map(|port| HttpPeer::new(("127.0.0.1", port), false, String::new())),
        next: AtomicUsize::new(0),
        check_site,
    };
    let mut conf = ServerConf::default();
    conf.threads = workers.into();
    conf.upstream_keepalive_pool_size = 256;
    conf.max_retries = 1; // 0.9.1 counts the initial attempt.
    let mut server = Server::new_with_opt_and_conf(None, conf);
    server.bootstrap();
    let mut service = http_proxy_service(&server.configuration, proxy);
    service.add_tcp(&format!("127.0.0.1:{listen}"));
    server.add_service(service);
    server.run_forever();
}
