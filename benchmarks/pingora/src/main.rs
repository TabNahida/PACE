use async_trait::async_trait;
#[cfg(feature = "tls")]
use pingora::listeners::tls::TlsSettings;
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
        let host = req.headers.get("host").map(|h| h.as_bytes());
        // An HTTP/2 client sends :authority in place of the HTTP/1 Host field.
        #[cfg(feature = "tls")]
        let host = host.or_else(|| req.uri.authority().map(|a| a.as_str().as_bytes()));
        let host = host.unwrap_or_default();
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
    let args: Vec<_> = std::env::args().skip(1).collect();
    let [port, threads, a, b, options @ ..] = args.as_slice() else {
        panic!("usage: pingora-peer PORT WORKERS ORIGIN_PORT_1 ORIGIN_PORT_2 [0 | --tls CERT KEY | --h2 CERT KEY]");
    };
    let parse = |value: &str| value.parse::<u16>().expect("numeric argument");
    let (listen, workers, first, second) = (parse(port), parse(threads), parse(a), parse(b));
    let check_site = match options {
        [] => true,
        [fixed] if fixed == "0" => false,
        #[cfg(feature = "tls")]
        [mode, _, _] if mode == "--tls" || mode == "--h2" => true,
        _ => panic!("invalid mode (build with --features tls for --tls or --h2)"),
    };
    let proxy = RoundRobin {
        peers: [first, second].map(|port| HttpPeer::new(("127.0.0.1", port), false, String::new())),
        next: AtomicUsize::new(0),
        check_site,
    };
    let conf = ServerConf {
        threads: workers.into(),
        upstream_keepalive_pool_size: 256,
        max_retries: 1, // 0.9.1 counts the initial attempt.
        ..Default::default()
    };
    let mut server = Server::new_with_opt_and_conf(None, conf);
    server.bootstrap();
    let mut service = http_proxy_service(&server.configuration, proxy);
    let addr = format!("127.0.0.1:{listen}");
    match options {
        #[cfg(feature = "tls")]
        [mode, cert, key] => {
            let mut tls = TlsSettings::intermediate(cert, key).expect("test certificate and key");
            if mode == "--h2" {
                tls.enable_h2();
            }
            service.add_tls_with_settings(&addr, None, tls);
        }
        _ => service.add_tcp(&addr),
    }
    server.add_service(service);
    server.run_forever();
}
