#!/usr/bin/env python3
"""Configure the pinned SecNetPerf sample for the PACE transport comparison."""
from pathlib import Path
import sys


def replace_once(source, old, new):
    if source.count(old) != 1:
        raise ValueError("unexpected SecNetPerf source: " + old.splitlines()[0])
    return source.replace(old, new, 1)


def prepare(repo):
    perf = repo / "src/perf"
    header = perf / "lib/SecNetPerf.h"
    updates = {
        header: replace_once(header.read_text(), "0x8000000", "0x400000"),
    }
    for name in ("PerfClient.h", "PerfServer.h"):
        path = perf / "lib" / name
        text = path.read_text()
        if name == "PerfClient.h":
            text = replace_once(
                text, ".SetIdleTimeoutMs(PERF_DEFAULT_IDLE_TIMEOUT)",
                ".SetIdleTimeoutMs(PERF_DEFAULT_IDLE_TIMEOUT)\n"
                "            .SetConnFlowControlWindow(PERF_DEFAULT_CONN_FLOW_CONTROL)",
            )
        updates[path] = replace_once(
            text, ".SetConnFlowControlWindow(PERF_DEFAULT_CONN_FLOW_CONTROL)",
            ".SetConnFlowControlWindow(PERF_DEFAULT_CONN_FLOW_CONTROL)\n"
            "            .SetStreamRecvWindowDefault(256 * 1024)",
        )

    app = perf / "bin/appmain.cpp"
    text = replace_once(
        app.read_text(), "    uint8_t CipherSuite = 0;",
        "    QUIC_CREDENTIAL_CONFIG FileCredentials{};\n"
        "    QUIC_CERTIFICATE_FILE Certificate{};\n"
        "    uint8_t CipherSuite = 0;",
    )
    text = replace_once(
        text,
        """    if (!TryGetTarget(argc, argv)) { // Only create certificate on server
        SelfSignedCredConfig =
            CxPlatGetSelfSignedCert(CXPLAT_SELF_SIGN_CERT_USER, FALSE, NULL);
        if (!SelfSignedCredConfig) {
            printf("Creating self signed certificate failed\\n");
            Status = QUIC_STATUS_INTERNAL_ERROR;
            goto Exit;
        }""",
        """    if (!TryGetTarget(argc, argv)) {
        if (!TryGetValue(argc, argv, "cert", &Certificate.CertificateFile) ||
            !TryGetValue(argc, argv, "key", &Certificate.PrivateKeyFile)) {
            printf("Specify the server certificate and key with -cert and -key\\n");
            Status = QUIC_STATUS_INVALID_PARAMETER;
            goto Exit;
        }
        FileCredentials.Type = QUIC_CREDENTIAL_TYPE_CERTIFICATE_FILE;
        FileCredentials.CertificateFile = &Certificate;
        SelfSignedCredConfig = &FileCredentials;""",
    )
    updates[app] = replace_once(
        text, """    if (SelfSignedCredConfig) {
        CxPlatFreeSelfSignedCert(SelfSignedCredConfig);
    }

""", "",
    )

    server = perf / "lib/PerfServer.cpp"
    text = server.read_text()
    first = text.index("    //\n    // Set up the special UDP listener")
    last = text.index("    return QUIC_STATUS_SUCCESS;\n}", first)
    text = text[:first] + text[last:]
    updates[server] = replace_once(
        text, """    if (!Server.Start(&LocalAddr)) {
        WriteOutput("Warning: TCP Server failed to start!\\n");
    }
""", "",
    )

    for path, text in updates.items():
        path.write_text(text)


if __name__ == "__main__":
    prepare(Path(sys.argv[1]))
