// SPDX-License-Identifier: GPL-2.0-or-later
package it.gssoft.lumenemu.spike;

import android.net.http.X509TrustManagerExtensions;

import java.io.ByteArrayInputStream;
import java.lang.reflect.Proxy;
import java.nio.charset.StandardCharsets;
import java.security.GeneralSecurityException;
import java.security.KeyStore;
import java.security.cert.CertificateFactory;
import java.security.cert.X509Certificate;

import javax.net.ssl.HttpsURLConnection;
import javax.net.ssl.SSLSession;
import javax.net.ssl.TrustManager;
import javax.net.ssl.TrustManagerFactory;
import javax.net.ssl.X509TrustManager;

final class Gen4HttpsTrust {
    private Gen4HttpsTrust() {}

    static boolean verify(byte[] hostname, byte[][] certificates) {
        return verify(hostname, certificates, null);
    }

    static boolean verify(byte[] hostname, byte[][] certificates, KeyStore anchors) {
        if (hostname == null || hostname.length == 0 || certificates == null
                || certificates.length == 0) return false;
        try {
            String host = new String(hostname, StandardCharsets.UTF_8);
            if (host.indexOf('\0') >= 0) return false;
            if (host.startsWith("[") && host.endsWith("]") && host.indexOf(':') >= 0) {
                host = host.substring(1, host.length() - 1);
            }
            CertificateFactory parser = CertificateFactory.getInstance("X.509");
            X509Certificate[] chain = new X509Certificate[certificates.length];
            for (int i = 0; i < chain.length; i++) {
                chain[i] = (X509Certificate) parser.generateCertificate(
                        new ByteArrayInputStream(certificates[i]));
            }
            TrustManagerFactory factory =
                    TrustManagerFactory.getInstance(TrustManagerFactory.getDefaultAlgorithm());
            factory.init(anchors);
            for (TrustManager manager : factory.getTrustManagers()) {
                if (manager instanceof X509TrustManager) {
                    X509TrustManagerExtensions verifier =
                            new X509TrustManagerExtensions((X509TrustManager) manager);
                    verifier.checkServerTrusted(chain, chain[0].getPublicKey().getAlgorithm(), host);
                    return HttpsURLConnection.getDefaultHostnameVerifier()
                            .verify(host, peerSession(host, chain));
                }
            }
        } catch (GeneralSecurityException | RuntimeException error) {
            return false;
        }
        return false;
    }

    // Mbed TLS owns the socket. Android's HTTPS hostname verifier reads the peer
    // certificates from SSLSession. Any unsupported session operation fails closed.
    private static SSLSession peerSession(String host, X509Certificate[] chain) {
        return (SSLSession) Proxy.newProxyInstance(SSLSession.class.getClassLoader(),
                new Class<?>[] { SSLSession.class }, (proxy, method, args) -> {
                    switch (method.getName()) {
                        case "getPeerCertificates": return chain.clone();
                        case "getPeerHost": return host;
                        default: throw new UnsupportedOperationException(method.getName());
                    }
                });
    }
}
