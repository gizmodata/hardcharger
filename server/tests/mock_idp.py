"""A small OpenID Connect identity provider for the sign-in tests: discovery, a JWKS, an
authorization endpoint that approves at once (it redirects the browser back to the
redirect URI with a code, as a provider does once the person has signed in), and a token
endpoint that trades the code for a signed ID token. It checks what a real provider checks:
the client id and secret, the redirect URI, single-use codes and PKCE (S256), and it puts
the request's nonce in the ID token. GizmoSQL 1.x's OAuth tests ran the same kind of mock
in C++."""

import base64
import datetime
import hashlib
import secrets
import http.server
import ipaddress
import json
import ssl
import threading
import urllib.parse

import jwt
from cryptography import x509
from cryptography.hazmat.primitives import hashes, serialization
from cryptography.hazmat.primitives.asymmetric import ec, rsa
from cryptography.x509.oid import NameOID


def b64url_uint(value: int, length: int | None = None) -> str:
    """`length`: the fixed size in bytes, which RFC 7518 §6.2.1.2 requires of an EC
    coordinate (32 for P-256). Without it, a coordinate with a leading zero byte (2 keys
    in 256) came out 31 bytes long and the server refused every token of that key."""
    raw = value.to_bytes(length=length or (value.bit_length() + 7) // 8, byteorder="big")
    return base64.urlsafe_b64encode(raw).rstrip(b"=").decode()


class MockIdP:
    """Serves on 127.0.0.1 (a free port). `audience`, `client_id` and `client_secret` are
    what the server under test must be configured with; `code` and `email` decide what
    the next token request gets. With `tls_dir`, it serves HTTPS with a certificate a
    private CA issued for 127.0.0.1; that CA's certificate is then `ca_file` (in `tls_dir`)."""

    def __init__(self, audience: str = "hardcharger-oauth-test", client_id: str = "test-client-id",
                 client_secret: str = "test-client-secret", algorithm: str = "RS256", tls_dir=None):
        self.audience = audience
        self.client_id = client_id
        self.client_secret = client_secret
        self.algorithm = algorithm
        self.kid = "test-key-1"
        if algorithm.startswith("ES"):
            self.key = ec.generate_private_key(curve=ec.SECP256R1())
        else:
            self.key = rsa.generate_private_key(public_exponent=65537, key_size=2048)
        self.email = "testuser@gizmodata.com"
        # What the next sign-in gets: refused at the provider (`deny`, with this text as its
        # error_description), or an ID token with another nonce (`nonce_override`).
        self.deny = False
        self.deny_description = "The user declined"
        self.nonce_override: str | None = None
        self.authorize_requests: list[dict] = []
        self.token_requests: list[dict] = []
        self.codes: dict[str, dict] = {}
        self.jwks_requests = 0
        # The Host header of every request, and whether discovery builds its endpoint URLs
        # from it (as providers behind a reverse proxy do) instead of from the issuer.
        self.hosts: list[tuple[str, str]] = []
        self.urls_from_host = False
        idp = self

        class Handler(http.server.BaseHTTPRequestHandler):
            def log_message(self, format, *args):  # quiet
                pass

            def reply(self, status: int, body, content_type: str = "application/json"):
                data = (json.dumps(body) if content_type == "application/json" else body).encode()
                self.send_response(status)
                self.send_header("Content-Type", content_type)
                self.send_header("Content-Length", str(len(data)))
                self.end_headers()
                self.wfile.write(data)

            def do_GET(self):
                path = urllib.parse.urlparse(self.path).path
                idp.hosts.append((path, self.headers.get("Host", "")))
                if path == "/.well-known/openid-configuration":
                    scheme = "https" if tls_dir is not None else "http"
                    base = f"{scheme}://{self.headers.get('Host', '')}" if idp.urls_from_host else idp.issuer
                    self.reply(status=200, body={"issuer": idp.issuer, "jwks_uri": f"{base}/jwks",
                                                 "authorization_endpoint": f"{base}/authorize",
                                                 "token_endpoint": f"{base}/token"})
                elif path == "/jwks":
                    idp.jwks_requests += 1
                    self.reply(status=200, body={"keys": [idp.jwk()]})
                elif path == "/authorize":
                    self.authorize(query=dict(urllib.parse.parse_qsl(urllib.parse.urlparse(self.path).query)))
                else:
                    self.reply(status=404, body={"error": "not_found"})

            def redirect(self, location: str):
                self.send_response(302)
                self.send_header("Location", location)
                self.send_header("Content-Length", "0")
                self.end_headers()

            def authorize(self, query: dict):
                idp.authorize_requests.append(query)
                redirect_uri = query.get("redirect_uri", "")
                if query.get("client_id") != idp.client_id or not redirect_uri:
                    return self.reply(status=400, body={"error": "invalid_request"})
                state = query.get("state", "")
                if idp.deny:
                    return self.redirect(location=redirect_uri + "?" + urllib.parse.urlencode(
                        {"error": "access_denied", "error_description": idp.deny_description, "state": state}))
                if query.get("response_type") != "code" or query.get("code_challenge_method") != "S256":
                    return self.reply(status=400, body={"error": "invalid_request"})
                code = secrets.token_urlsafe(nbytes=16)
                idp.codes[code] = {"challenge": query.get("code_challenge"), "nonce": query.get("nonce"),
                                   "redirect_uri": redirect_uri, "email": idp.email}
                self.redirect(location=redirect_uri + "?" + urllib.parse.urlencode({"code": code, "state": state}))

            def do_POST(self):
                idp.hosts.append((urllib.parse.urlparse(self.path).path, self.headers.get("Host", "")))
                length = int(self.headers.get("Content-Length", "0"))
                form = dict(urllib.parse.parse_qsl(self.rfile.read(length).decode()))
                idp.token_requests.append(form)
                if urllib.parse.urlparse(self.path).path != "/token":
                    return self.reply(status=404, body={"error": "not_found"})
                if form.get("grant_type") != "authorization_code":
                    return self.reply(status=400, body={"error": "unsupported_grant_type"})
                if form.get("client_id") != idp.client_id or form.get("client_secret") != idp.client_secret:
                    return self.reply(status=401, body={"error": "invalid_client"})
                grant = idp.codes.pop(form.get("code", ""), None)  # single use
                if grant is None or grant["redirect_uri"] != form.get("redirect_uri"):
                    return self.reply(status=400, body={"error": "invalid_grant",
                                                        "error_description": "the code is not valid"})
                verifier = form.get("code_verifier", "")
                challenge = base64.urlsafe_b64encode(hashlib.sha256(verifier.encode()).digest()).rstrip(b"=").decode()
                if challenge != grant["challenge"]:
                    return self.reply(status=400, body={"error": "invalid_grant",
                                                        "error_description": "PKCE verification failed"})
                nonce = idp.nonce_override if idp.nonce_override is not None else grant["nonce"]
                self.reply(status=200, body={"access_token": "unused", "token_type": "Bearer",
                                             "id_token": idp.id_token(email=grant["email"], nonce=nonce)})

        self.server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        self.ca_file = None
        if tls_dir is not None:
            self.ca_file, cert_file, key_file = private_ca_certificate(directory=tls_dir)
            context = ssl.SSLContext(protocol=ssl.PROTOCOL_TLS_SERVER)
            context.load_cert_chain(certfile=str(cert_file), keyfile=str(key_file))
            self.server.socket = context.wrap_socket(sock=self.server.socket, server_side=True)
        scheme = "https" if tls_dir is not None else "http"
        self.issuer = f"{scheme}://127.0.0.1:{self.server.server_address[1]}"
        self.thread = threading.Thread(target=self.server.serve_forever, daemon=True)
        self.thread.start()

    def jwk(self) -> dict:
        public = self.key.public_key().public_numbers()
        if self.algorithm.startswith("ES"):
            return {"kty": "EC", "kid": self.kid, "alg": self.algorithm, "use": "sig", "crv": "P-256",
                    "x": b64url_uint(public.x, length=32), "y": b64url_uint(public.y, length=32)}
        return {"kty": "RSA", "kid": self.kid, "alg": self.algorithm, "use": "sig",
                "n": b64url_uint(public.n), "e": b64url_uint(public.e)}

    def id_token(self, email: str, kid: str | None = None, key=None, **claims) -> str:
        now = datetime.datetime.now(tz=datetime.UTC)
        payload = {"iss": self.issuer, "aud": self.audience, "sub": email, "email": email, "iat": now,
                   "exp": now + datetime.timedelta(minutes=5),
                   **{name: value for name, value in claims.items() if value is not None}}
        return jwt.encode(payload=payload, key=key or self.key, algorithm=self.algorithm,
                          headers={"kid": kid or self.kid})

    def stop(self) -> None:
        self.server.shutdown()
        self.server.server_close()


def private_ca_certificate(directory):
    """A private CA and a server certificate it issued for 127.0.0.1, written to `directory`:
    returns (ca_file, cert_file, key_file)."""
    now = datetime.datetime.now(tz=datetime.UTC)
    ca_key = ec.generate_private_key(curve=ec.SECP256R1())
    ca_name = x509.Name([x509.NameAttribute(oid=NameOID.COMMON_NAME, value="Mock IdP test CA")])
    ca = (x509.CertificateBuilder().subject_name(ca_name).issuer_name(ca_name).public_key(ca_key.public_key())
          .serial_number(x509.random_serial_number()).not_valid_before(now - datetime.timedelta(minutes=1))
          .not_valid_after(now + datetime.timedelta(days=1))
          .add_extension(extval=x509.BasicConstraints(ca=True, path_length=0), critical=True)
          .add_extension(extval=x509.SubjectKeyIdentifier.from_public_key(ca_key.public_key()), critical=False)
          .add_extension(extval=x509.KeyUsage(digital_signature=False, content_commitment=False,
                                              key_encipherment=False, data_encipherment=False, key_agreement=False,
                                              key_cert_sign=True, crl_sign=True, encipher_only=False,
                                              decipher_only=False), critical=True)
          .sign(private_key=ca_key, algorithm=hashes.SHA256()))
    key = ec.generate_private_key(curve=ec.SECP256R1())
    cert = (x509.CertificateBuilder()
            .subject_name(x509.Name([x509.NameAttribute(oid=NameOID.COMMON_NAME, value="127.0.0.1")]))
            .issuer_name(ca_name).public_key(key.public_key()).serial_number(x509.random_serial_number())
            .not_valid_before(now - datetime.timedelta(minutes=1)).not_valid_after(now + datetime.timedelta(days=1))
            .add_extension(extval=x509.SubjectAlternativeName([x509.IPAddress(ipaddress.ip_address("127.0.0.1"))]),
                           critical=False)
            .add_extension(extval=x509.BasicConstraints(ca=False, path_length=None), critical=True)
            .add_extension(extval=x509.ExtendedKeyUsage([x509.oid.ExtendedKeyUsageOID.SERVER_AUTH]), critical=False)
            .add_extension(extval=x509.AuthorityKeyIdentifier.from_issuer_public_key(ca_key.public_key()),
                           critical=False)
            .sign(private_key=ca_key, algorithm=hashes.SHA256()))
    ca_file, cert_file, key_file = directory / "idp-ca.pem", directory / "idp-cert.pem", directory / "idp-key.pem"
    ca_file.write_bytes(ca.public_bytes(encoding=serialization.Encoding.PEM))
    cert_file.write_bytes(cert.public_bytes(encoding=serialization.Encoding.PEM))
    key_file.write_bytes(key.private_bytes(encoding=serialization.Encoding.PEM,
                                           format=serialization.PrivateFormat.PKCS8,
                                           encryption_algorithm=serialization.NoEncryption()))
    return ca_file, cert_file, key_file


def self_signed_https(tmp_path, body: bytes = b"{}", dns_name: str | None = None):
    """An HTTPS server on 127.0.0.1 with a self-signed certificate for that address (or
    only for `dns_name`); returns (url, ca_file, server). Trusting ca_file makes it verify."""
    key = rsa.generate_private_key(public_exponent=65537, key_size=2048)
    name = x509.Name([x509.NameAttribute(oid=NameOID.COMMON_NAME, value="127.0.0.1")])
    now = datetime.datetime.now(tz=datetime.UTC)
    cert = (x509.CertificateBuilder().subject_name(name).issuer_name(name).public_key(key.public_key())
            .serial_number(x509.random_serial_number()).not_valid_before(now - datetime.timedelta(minutes=1))
            .not_valid_after(now + datetime.timedelta(days=1))
            .add_extension(extval=x509.SubjectAlternativeName(
                [x509.DNSName(dns_name)] if dns_name else [x509.IPAddress(ipaddress.ip_address("127.0.0.1"))]),
                critical=False)
            .add_extension(extval=x509.BasicConstraints(ca=True, path_length=None), critical=True)
            .sign(private_key=key, algorithm=hashes.SHA256()))
    cert_file = tmp_path / "https-cert.pem"
    key_file = tmp_path / "https-key.pem"
    cert_file.write_bytes(cert.public_bytes(encoding=serialization.Encoding.PEM))
    key_file.write_bytes(key.private_bytes(encoding=serialization.Encoding.PEM,
                                           format=serialization.PrivateFormat.PKCS8,
                                           encryption_algorithm=serialization.NoEncryption()))

    class Handler(http.server.BaseHTTPRequestHandler):
        def log_message(self, format, *args):
            pass

        def do_GET(self):
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

    server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
    context = ssl.SSLContext(protocol=ssl.PROTOCOL_TLS_SERVER)
    context.load_cert_chain(certfile=str(cert_file), keyfile=str(key_file))
    server.socket = context.wrap_socket(sock=server.socket, server_side=True)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    return f"https://127.0.0.1:{server.server_address[1]}/probe", cert_file, server
