#[cfg(feature = "verification-timing")]
mod timing;

use std::env;
use std::fmt::Write as _;
use std::sync::Arc;
use std::time::{Duration, Instant};

use rustls::client::{EchGreaseConfig, EchMode, Resumption};
use rustls::crypto::aws_lc_rs::{self, cipher_suite, hpke, kx_group};
use rustls::crypto::hpke::Hpke;
use rustls::pki_types::{pem::PemObject, CertificateDer, PrivateKeyDer, ServerName};
use rustls::{
    ClientConfig, ClientConnection, Connection, HandshakeKind, NamedGroup, ProtocolVersion,
    RootCertStore, ServerConfig, ServerConnection,
};

struct Pair {
    client: Arc<ClientConfig>,
    server: Arc<ServerConfig>,
    group: NamedGroup,
    name: &'static str,
}

impl Pair {
    fn new(group: &str, grease: &str, name: &'static str) -> Self {
        let kx = match group {
            "x" => kx_group::X25519,
            "hybrid" => kx_group::X25519MLKEM768,
            _ => panic!("expected x or hybrid"),
        };
        #[cfg(feature = "finish-timing")]
        let kx: &'static dyn rustls::crypto::SupportedKxGroup =
            Box::leak(Box::new(timing::TimedGroup(kx)));
        let mut provider = aws_lc_rs::default_provider();
        provider.kx_groups = vec![kx];
        provider.cipher_suites = vec![cipher_suite::TLS13_AES_128_GCM_SHA256];
        #[cfg(feature = "finish-timing")]
        {
            provider.cipher_suites[0] = timing::transcript::suite(provider.cipher_suites[0]);
        }
        let provider = Arc::new(provider);
        let builder = ClientConfig::builder_with_provider(provider.clone());
        let suite: Option<&dyn Hpke> = match grease {
            "off" => None,
            "aes" => Some(hpke::DH_KEM_X25519_HKDF_SHA256_AES_128),
            "chacha" => Some(hpke::DH_KEM_X25519_HKDF_SHA256_CHACHA20_POLY1305),
            _ => panic!("expected off, aes or chacha"),
        };
        let builder = match suite {
            None => builder.with_protocol_versions(&[&rustls::version::TLS13]),
            Some(suite) => {
                let (placeholder, _) = suite.generate_key_pair().unwrap();
                builder.with_ech(EchMode::Grease(EchGreaseConfig::new(suite, placeholder)))
            }
        }
        .unwrap();
        let mut roots = RootCertStore::empty();
        roots
            .add(
                CertificateDer::from_pem_file(if name == "localhost" {
                    "tests/certs/ca.pem"
                } else {
                    "tests/certs/sni-ca.pem"
                })
                .unwrap(),
            )
            .unwrap();
        #[cfg(not(feature = "verification-timing"))]
        let authenticated = builder.with_root_certificates(roots);
        #[cfg(feature = "verification-timing")]
        let authenticated = {
            let verifier = rustls::client::WebPkiServerVerifier::builder_with_provider(
                Arc::new(roots),
                provider.clone(),
            )
            .build()
            .unwrap();
            builder
                .dangerous()
                .with_custom_certificate_verifier(Arc::new(timing::TimedVerifier(verifier)))
        };
        let mut client = authenticated.with_no_client_auth();
        client.resumption = Resumption::disabled();
        let mut server = ServerConfig::builder_with_provider(provider)
            .with_protocol_versions(&[&rustls::version::TLS13])
            .unwrap()
            .with_no_client_auth()
            .with_single_cert(
                vec![CertificateDer::from_pem_file(format!("tests/certs/{name}.pem")).unwrap()],
                PrivateKeyDer::from_pem_file(format!("tests/certs/{name}-key.pem")).unwrap(),
            )
            .unwrap();
        server.send_tls13_tickets = 0;
        Self {
            client: Arc::new(client),
            server: Arc::new(server),
            group: kx.name(),
            name,
        }
    }

    fn once(&self, first_hello: Option<&mut Vec<u8>>) -> [Duration; 4] {
        let start = Instant::now();
        let mut client = Connection::Client(
            ClientConnection::new(
                self.client.clone(),
                ServerName::try_from(self.name).unwrap(),
            )
            .unwrap(),
        );
        let mut server = Connection::Server(ServerConnection::new(self.server.clone()).unwrap());
        let hello = drain(&mut client);
        if let Some(copy) = first_hello {
            copy.extend_from_slice(&hello);
        }
        let hello_done = Instant::now();
        receive(&mut server, &hello);
        let response = drain(&mut server);
        let server_done = Instant::now();
        #[cfg(feature = "finish-timing")]
        timing::transcript::CLIENT_FINISH.set(true);
        receive(&mut client, &response);
        let finished = drain(&mut client);
        #[cfg(feature = "finish-timing")]
        timing::transcript::CLIENT_FINISH.set(false);
        let client_done = Instant::now();
        receive(&mut server, &finished);
        for conn in [&client, &server] {
            assert!(!conn.is_handshaking() && !conn.wants_write());
            assert_eq!(conn.handshake_kind(), Some(HandshakeKind::Full));
            assert_eq!(conn.protocol_version(), Some(ProtocolVersion::TLSv1_3));
            assert_eq!(
                conn.negotiated_key_exchange_group().unwrap().name(),
                self.group
            );
            assert_eq!(
                conn.negotiated_cipher_suite().unwrap().suite(),
                cipher_suite::TLS13_AES_128_GCM_SHA256.suite()
            );
        }
        drop((client, server, hello, response, finished));
        [
            hello_done - start,
            server_done - hello_done,
            client_done - server_done,
            client_done.elapsed(),
        ]
    }
}

fn drain(conn: &mut Connection) -> Vec<u8> {
    let mut wire = Vec::new();
    while conn.wants_write() {
        assert!(conn.write_tls(&mut wire).unwrap() > 0);
    }
    assert!(!wire.is_empty());
    wire
}

fn receive(conn: &mut Connection, mut flight: &[u8]) {
    while !flight.is_empty() {
        assert!(conn.read_tls(&mut flight).unwrap() > 0);
        conn.process_new_packets().unwrap();
    }
}

fn main() {
    let args: Vec<_> = env::args().collect();
    assert!(args.len() == 4 || (args.len() == 5 && args[4] == "rotate"));
    let n: usize = args[3].parse().unwrap();
    assert!(n > 0);
    let pair = Pair::new(&args[1], &args[2], "localhost");
    let alternate = (args.len() == 5).then(|| Pair::new(&args[1], &args[2], "a.example"));
    let peer = |i| {
        if i % 2 == 1 {
            alternate.as_ref().unwrap_or(&pair)
        } else {
            &pair
        }
    };
    let mut hello = Vec::new();
    pair.once(Some(&mut hello));
    for i in 1..20 {
        peer(i).once(None);
    }
    #[cfg(feature = "verification-timing")]
    {
        #[cfg(feature = "finish-timing")]
        {
            timing::KX.set(Duration::ZERO);
            timing::transcript::TOTAL.set(Duration::ZERO);
        }
        timing::CHAIN.set(Duration::ZERO);
        timing::SIGNATURE.set(Duration::ZERO);
    }
    let mut phases = [Duration::ZERO; 4];
    let start = Instant::now();
    for i in 0..n {
        for (sum, duration) in phases.iter_mut().zip(peer(i).once(None)) {
            *sum += duration;
        }
    }
    let rate = n as f64 / start.elapsed().as_secs_f64();
    let mut output = format!("{rate:.3}");
    for duration in phases {
        write!(output, ",{:.5}", duration.as_secs_f64() * 1e6 / n as f64).unwrap();
    }
    #[cfg(feature = "verification-timing")]
    for duration in [timing::CHAIN.get(), timing::SIGNATURE.get()] {
        assert!(duration > Duration::ZERO);
        write!(output, ",{:.5}", duration.as_secs_f64() * 1e6 / n as f64).unwrap();
    }
    #[cfg(feature = "finish-timing")]
    {
        for duration in [timing::KX.get(), timing::transcript::TOTAL.get()] {
            assert!(duration > Duration::ZERO);
            write!(output, ",{:.5}", duration.as_secs_f64() * 1e6 / n as f64).unwrap();
        }
    }
    output.push(',');
    for byte in hello {
        write!(output, "{byte:02x}").unwrap();
    }
    println!("{output}");
}
