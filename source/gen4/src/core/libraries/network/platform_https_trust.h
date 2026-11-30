// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#ifdef __ANDROID__
#include "android_https_trust.h"
#else
#include "ios_https_trust.h"
#endif

namespace Libraries::Http {

inline void ConfigurePlatformHttpsVerification(httplib::Client& client, const std::string& host,
                                              bool verify_server) {
    if (verify_server) {
        client.set_session_verifier([host](httplib::tls::session_t session) {
            return VerifyPlatformHttpsPeer(session, host)
                       ? httplib::SSLVerifierResponse::CertificateAccepted
                       : httplib::SSLVerifierResponse::CertificateRejected;
        });
    }
    // The OS verifies the presented chain and hostname before HTTP can send any data.
    client.enable_server_certificate_verification(false);
}

} // namespace Libraries::Http
