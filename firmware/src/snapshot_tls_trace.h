#pragma once

namespace snapshot_tls {

struct Failure {
    int senderCode = 0;
    int tlsCode = 0;
    bool sawTls = false;
};

// One Arduino send_ssl_data call can retry mbedtls_ssl_write many times.
// A transient WANT followed by progress is not a failure.
struct Observer {
    Failure failure{};
    int last = 0;
    bool saw = false;
    void beginSend() { saw = false; }
    void onTlsReturn(int rc) { last = rc; saw = true; }
    void endSend(int rc) {
        failure = rc < 0 ? Failure{rc, saw ? last : 0, saw} : Failure{};
    }
};

inline const char* kind(const Failure& f, int wantRead, int wantWrite) {
    if (!f.sawTls || f.senderCode >= 0) return nullptr;
    if (f.tlsCode == wantRead) return "want_read";
    if (f.tlsCode == wantWrite) return "want_write";
    if (f.tlsCode == 0) return "zero";
    return f.tlsCode < 0 ? "tls_error" : nullptr;
}

void begin();
Failure finish();

}  // namespace snapshot_tls
