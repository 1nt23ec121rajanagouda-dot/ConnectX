#!/usr/bin/env bash
set -euo pipefail

OUT_DIR="${1:-certs}"
mkdir -p "$OUT_DIR"

CA_KEY="$OUT_DIR/ca.key"
CA_CRT="$OUT_DIR/ca.crt"
SRV_KEY="$OUT_DIR/server.key"
SRV_CSR="$OUT_DIR/server.csr"
SRV_CRT="$OUT_DIR/server.crt"
EXT_CFG="$OUT_DIR/server_ext.cnf"

if [[ -f "$CA_CRT" && -f "$SRV_CRT" && -f "$SRV_KEY" ]]; then
  echo "Certificates already exist in $OUT_DIR (pass a clean directory or remove files to regenerate)."
  exit 0
fi

# 1. Generate local Development CA (4096-bit RSA or ECDSA P-256)
openssl genrsa -out "$CA_KEY" 2048 >/dev/null 2>&1
chmod 600 "$CA_KEY"
openssl req -x509 -new -nodes -key "$CA_KEY" -sha256 -days 365 \
  -subj "/CN=ConnectX Local Dev CA/O=ConnectX" \
  -out "$CA_CRT" >/dev/null 2>&1

# 2. Generate Server Private Key and CSR
openssl genrsa -out "$SRV_KEY" 2048 >/dev/null 2>&1
chmod 600 "$SRV_KEY"
openssl req -new -key "$SRV_KEY" \
  -subj "/CN=localhost/O=ConnectX Server" \
  -out "$SRV_CSR" >/dev/null 2>&1

# 3. Sign Server Certificate with SANs for localhost and 127.0.0.1
cat > "$EXT_CFG" <<'EOF'
authorityKeyIdentifier=keyid,issuer
basicConstraints=CA:FALSE
keyUsage = digitalSignature, keyEncipherment
extendedKeyUsage = serverAuth
subjectAltName = @alt_names

[alt_names]
DNS.1 = localhost
IP.1 = 127.0.0.1
IP.2 = ::1
EOF

openssl x509 -req -in "$SRV_CSR" -CA "$CA_CRT" -CAkey "$CA_KEY" -CAcreateserial \
  -out "$SRV_CRT" -days 365 -sha256 -extfile "$EXT_CFG" >/dev/null 2>&1

rm -f "$SRV_CSR" "$EXT_CFG" "$OUT_DIR/ca.srl"
echo "Generated local CA and localhost TLS certificate in $OUT_DIR"
