use bytes::Bytes;
use futures_util::{SinkExt, StreamExt};
use http_body_util::Full;
use hyper::{body::Incoming, server::conn, service::service_fn, Request, Response};
use hyper_util::rt::{TokioExecutor, TokioIo};
use rustls::{
    crypto::aws_lc_rs,
    pki_types::{pem::PemObject, CertificateDer, PrivateKeyDer},
    ServerConfig,
};
use std::{error::Error, sync::Arc};
use tokio::{
    io::{AsyncRead, AsyncReadExt, AsyncWrite, AsyncWriteExt},
    net::{TcpListener, TcpStream},
};
use tokio_rustls::TlsAcceptor;

type Result<T> = std::result::Result<T, Box<dyn Error + Send + Sync>>;

fn config(args: &[String]) -> Result<ServerConfig> {
    let mut provider = aws_lc_rs::default_provider();
    provider.kx_groups = vec![if args.get(7).map(String::as_str) == Some("P-256") {
        aws_lc_rs::kx_group::SECP256R1
    } else {
        aws_lc_rs::kx_group::X25519
    }];
    let tls12 = args.get(6).map(String::as_str) == Some("12");
    if !tls12 {
        provider.cipher_suites = vec![aws_lc_rs::cipher_suite::TLS13_AES_128_GCM_SHA256];
    }
    let mut tls = ServerConfig::builder_with_provider(Arc::new(provider))
        .with_protocol_versions(&[if tls12 {
            &rustls::version::TLS12
        } else {
            &rustls::version::TLS13
        }])?
        .with_no_client_auth()
        .with_single_cert(
            CertificateDer::pem_file_iter(&args[4])?.collect::<std::result::Result<_, _>>()?,
            PrivateKeyDer::from_pem_file(&args[5])?,
        )?;
    tls.send_tls13_tickets = 0;
    tls.session_storage = Arc::new(rustls::server::NoServerSessionStorage {});
    if args.get(8).map(String::as_str) == Some("resumed") {
        tls.ticketer = aws_lc_rs::Ticketer::new()?;
        tls.send_tls13_tickets = 1;
    }
    if args[1] == "h2-tls" {
        tls.alpn_protocols = vec![b"h2".to_vec()];
    }
    if args[1] == "quic" {
        tls.alpn_protocols = vec![b"perf".to_vec()];
    }
    Ok(tls)
}

async fn respond(req: Request<Incoming>) -> Result<Response<Full<Bytes>>> {
    static DATA: [u8; 4096] = [b'x'; 4096];
    let (status, size) = match req.uri().path() {
        "/64.bin" => (200, 64),
        "/4096.bin" => (200, 4096),
        _ => (404, 0),
    };
    Ok(Response::builder()
        .status(status)
        .header("content-type", "application/octet-stream")
        .body(Full::new(Bytes::from_static(&DATA[..size])))?)
}

async fn http(io: impl AsyncRead + AsyncWrite + Unpin + Send + 'static, h2: bool) -> Result<()> {
    let io = TokioIo::new(io);
    if h2 {
        conn::http2::Builder::new(TokioExecutor::new())
            .serve_connection(io, service_fn(respond))
            .await?;
    } else {
        conn::http1::Builder::new()
            .serve_connection(io, service_fn(respond))
            .await?;
    }
    Ok(())
}

async fn serve(mut io: TcpStream, mode: &str, tls: Option<TlsAcceptor>) -> Result<()> {
    io.set_nodelay(true)?;
    if let Some(acceptor) = tls {
        let mut stream = acceptor.accept(io).await?;
        if mode == "tls" {
            if stream.read(&mut [0]).await? != 0 {
                return Err("unexpected application data".into());
            }
            stream.shutdown().await?;
        } else {
            http(stream, mode.starts_with("h2")).await?;
        }
    } else if mode == "tcp" {
        let mut buf = [0; 65536];
        loop {
            let n = io.read(&mut buf).await?;
            if n == 0 {
                break;
            }
            io.write_all(&buf[..n]).await?;
        }
    } else if mode == "ws" {
        let mut stream = tokio_tungstenite::accept_async(io).await?;
        while let Some(message) = stream.next().await {
            let message = message?;
            if message.is_close() {
                stream.flush().await?;
                break;
            }
            stream.send(message).await?;
        }
    } else {
        http(io, mode == "h2").await?;
    }
    Ok(())
}

async fn perf_stream(mut send: quinn::SendStream, mut recv: quinn::RecvStream) -> Result<()> {
    let mut length = [0; 8];
    recv.read_exact(&mut length).await?;
    let mut remaining = u64::from_be_bytes(length);
    if remaining > 67108864 {
        return Err("oversized response".into());
    }
    recv.read_to_end(56).await?;
    static ZERO: [u8; 65536] = [0; 65536];
    while remaining > 0 {
        let count = remaining.min(ZERO.len() as u64) as usize;
        send.write_all(&ZERO[..count]).await?;
        remaining -= count as u64;
    }
    send.finish()?;
    Ok(())
}

async fn run(args: Vec<String>) -> Result<()> {
    let addr = format!("127.0.0.1:{}", args[2]);
    if args[1] == "quic" {
        let crypto = quinn::crypto::rustls::QuicServerConfig::try_from(config(&args)?)?;
        let mut server = quinn::ServerConfig::with_crypto(Arc::new(crypto));
        let transport = Arc::get_mut(&mut server.transport).unwrap();
        transport
            .receive_window(4194304u32.into())
            .stream_receive_window(262144u32.into())
            .congestion_controller_factory(Arc::new(quinn::congestion::CubicConfig::default()));
        let endpoint = quinn::Endpoint::server(server, addr.parse()?)?;
        while let Some(incoming) = endpoint.accept().await {
            tokio::spawn(async move {
                if let Ok(c) = incoming.await {
                    while let Ok((s, r)) = c.accept_bi().await {
                        tokio::spawn(perf_stream(s, r));
                    }
                }
            });
        }
        return Ok(());
    }
    let listener = TcpListener::bind(addr).await?;
    let mode = Arc::new(args[1].clone());
    let tls = if args.len() >= 6 {
        Some(TlsAcceptor::from(Arc::new(config(&args)?)))
    } else {
        None
    };
    loop {
        let (socket, _) = listener.accept().await?;
        let (mode, tls) = (mode.clone(), tls.clone());
        tokio::spawn(async move { serve(socket, &mode, tls).await });
    }
}

fn main() -> Result<()> {
    let args: Vec<_> = std::env::args().collect();
    let mut rt = if args[1].starts_with('h') {
        let mut rt = tokio::runtime::Builder::new_multi_thread();
        rt.worker_threads(args[3].parse()?);
        rt
    } else {
        tokio::runtime::Builder::new_current_thread()
    };
    rt.enable_all().build()?.block_on(run(args))
}
