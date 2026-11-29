// Measure the standard verifier in diagnostic builds. Every validation result is forwarded intact.
use rustls::client::{
    danger::{HandshakeSignatureValid, ServerCertVerified, ServerCertVerifier},
    WebPkiServerVerifier,
};
use rustls::pki_types::{CertificateDer, ServerName, UnixTime};
use rustls::{DigitallySignedStruct, Error, SignatureScheme};
use std::cell::Cell;
use std::sync::Arc;
use std::time::{Duration, Instant};

thread_local! {
    pub static CHAIN: Cell<Duration> = const { Cell::new(Duration::ZERO) };
    pub static SIGNATURE: Cell<Duration> = const { Cell::new(Duration::ZERO) };
}

#[derive(Debug)]
pub struct TimedVerifier(pub Arc<WebPkiServerVerifier>);

impl ServerCertVerifier for TimedVerifier {
    fn verify_server_cert(
        &self,
        leaf: &CertificateDer<'_>,
        intermediates: &[CertificateDer<'_>],
        name: &ServerName<'_>,
        staple: &[u8],
        now: UnixTime,
    ) -> Result<ServerCertVerified, Error> {
        let start = Instant::now();
        let result = self
            .0
            .verify_server_cert(leaf, intermediates, name, staple, now);
        CHAIN.set(CHAIN.get() + start.elapsed());
        result
    }
    fn verify_tls13_signature(
        &self,
        msg: &[u8],
        cert: &CertificateDer<'_>,
        sig: &DigitallySignedStruct,
    ) -> Result<HandshakeSignatureValid, Error> {
        let start = Instant::now();
        let result = self.0.verify_tls13_signature(msg, cert, sig);
        SIGNATURE.set(SIGNATURE.get() + start.elapsed());
        result
    }
    fn verify_tls12_signature(
        &self,
        msg: &[u8],
        cert: &CertificateDer<'_>,
        sig: &DigitallySignedStruct,
    ) -> Result<HandshakeSignatureValid, Error> {
        self.0.verify_tls12_signature(msg, cert, sig)
    }
    fn supported_verify_schemes(&self) -> Vec<SignatureScheme> {
        self.0.supported_verify_schemes()
    }
}

#[cfg(feature = "finish-timing")]
pub use kx::{TimedGroup, KX};

#[cfg(feature = "finish-timing")]
mod kx {
    use super::*;
    use rustls::crypto::{ActiveKeyExchange, CompletedKeyExchange, SharedSecret, SupportedKxGroup};
    use rustls::NamedGroup;

    thread_local! {pub static KX: Cell<Duration> = const { Cell::new(Duration::ZERO) };}

    #[derive(Debug)]
    pub struct TimedGroup(pub &'static dyn SupportedKxGroup);

    impl SupportedKxGroup for TimedGroup {
        fn start(&self) -> Result<Box<dyn ActiveKeyExchange>, Error> {
            Ok(Box::new(Active(self.0.start()?)))
        }
        fn name(&self) -> NamedGroup {
            self.0.name()
        }
        fn start_and_complete(&self, peer: &[u8]) -> Result<CompletedKeyExchange, Error> {
            self.0.start_and_complete(peer)
        }
    }

    struct Active(Box<dyn ActiveKeyExchange>);
    impl ActiveKeyExchange for Active {
        fn pub_key(&self) -> &[u8] {
            self.0.pub_key()
        }
        fn group(&self) -> NamedGroup {
            self.0.group()
        }
        fn hybrid_component(&self) -> Option<(NamedGroup, &[u8])> {
            self.0.hybrid_component()
        }
        fn complete_hybrid_component(self: Box<Self>, peer: &[u8]) -> Result<SharedSecret, Error> {
            self.0.complete_hybrid_component(peer)
        }
        fn complete(self: Box<Self>, peer: &[u8]) -> Result<SharedSecret, Error> {
            let start = Instant::now();
            let result = self.0.complete(peer);
            KX.set(KX.get() + start.elapsed());
            result
        }
    }
}

#[cfg(feature = "finish-timing")]
pub mod transcript {
    use super::*;
    use rustls::crypto::hash::{Context, Hash, HashAlgorithm, Output};
    use rustls::{CipherSuiteCommon, SupportedCipherSuite, Tls13CipherSuite};

    thread_local! {
        pub static CLIENT_FINISH: Cell<bool> = const { Cell::new(false) };
        pub static TOTAL: Cell<Duration> = const { Cell::new(Duration::ZERO) };
    }

    fn timed<T>(f: impl FnOnce() -> T) -> T {
        if !CLIENT_FINISH.get() {
            return f();
        }
        let start = Instant::now();
        let out = f();
        TOTAL.set(TOTAL.get() + start.elapsed());
        out
    }

    pub fn suite(original: SupportedCipherSuite) -> SupportedCipherSuite {
        let s = original.tls13().unwrap();
        SupportedCipherSuite::Tls13(Box::leak(Box::new(Tls13CipherSuite {
            common: CipherSuiteCommon {
                suite: s.common.suite,
                hash_provider: Box::leak(Box::new(TimedHash(s.common.hash_provider))),
                confidentiality_limit: s.common.confidentiality_limit,
            },
            hkdf_provider: s.hkdf_provider,
            aead_alg: s.aead_alg,
            quic: s.quic,
        })))
    }

    struct TimedHash(&'static dyn Hash);
    impl Hash for TimedHash {
        fn start(&self) -> Box<dyn Context> {
            Box::new(TimedContext(timed(|| self.0.start())))
        }
        fn hash(&self, input: &[u8]) -> Output {
            timed(|| self.0.hash(input))
        }
        fn output_len(&self) -> usize {
            self.0.output_len()
        }
        fn algorithm(&self) -> HashAlgorithm {
            self.0.algorithm()
        }
        fn fips(&self) -> bool {
            self.0.fips()
        }
    }

    struct TimedContext(Box<dyn Context>);
    impl Context for TimedContext {
        fn fork_finish(&self) -> Output {
            timed(|| self.0.fork_finish())
        }
        fn fork(&self) -> Box<dyn Context> {
            Box::new(Self(timed(|| self.0.fork())))
        }
        fn finish(self: Box<Self>) -> Output {
            timed(|| self.0.finish())
        }
        fn update(&mut self, data: &[u8]) {
            timed(|| self.0.update(data))
        }
    }
}
