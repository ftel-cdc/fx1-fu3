#!/usr/bin/env bash
# Issue a TLS certificate for a lab MQTT broker (EMQX) from a local test CA, for NET_TLS remote mode.
#
#   tools/make_broker_cert.sh <out-dir> <broker-name> [broker-ipv4]
#   e.g. tools/make_broker_cert.sh ~/fx1-emqx-pki emqx.lab 172.27.54.56
#
# Creates (once) a CA in <out-dir>/ca.{key,pem}, then <out-dir>/<broker-name>.{key,pem}: ECDSA P-256,
# SAN DNS:<broker-name> (+ IP:<broker-ipv4>), signed by the CA. Keys stay in <out-dir>; never commit
# them. EMQX 5 (etc/emqx.conf or the dashboard, listener ssl:default on 8883):
#   ssl_options { cacertfile = "<out-dir>/ca.pem", certfile = "<out-dir>/<broker-name>.pem",
#                 keyfile = "<out-dir>/<broker-name>.key", verify = verify_none }   # one-way TLS
# Firmware: copy <out-dir>/ca.pem to certs/, set CONFIG_NET_TLS_CA_FILE to it and
# CONFIG_NET_TLS_MQTT_HOST to <broker-name> (with a DNS record) or to <broker-ipv4>.
set -euo pipefail
[ $# -ge 2 ] || { sed -n '2,15p' "$0"; exit 2; }
out=$1 name=$2 ip=${3:-}
mkdir -p "$out"
umask 077
if [ ! -f "$out/ca.key" ]; then
  openssl req -x509 -newkey rsa:2048 -nodes -keyout "$out/ca.key" -out "$out/ca.pem" -days 3650 -sha256 \
    -subj "/O=FX1 LAB TEST ONLY/CN=FX1 Lab Test CA" \
    -addext "basicConstraints=critical,CA:TRUE" -addext "keyUsage=critical,keyCertSign,cRLSign"
fi
san="DNS:$name"
[ -n "$ip" ] && san="$san,IP:$ip"
openssl req -new -newkey ec -pkeyopt ec_paramgen_curve:P-256 -nodes -keyout "$out/$name.key" \
  -out "$out/$name.csr" -subj "/O=FX1 LAB TEST ONLY/CN=$name"
openssl x509 -req -in "$out/$name.csr" -CA "$out/ca.pem" -CAkey "$out/ca.key" -CAcreateserial \
  -out "$out/$name.pem" -days 825 -sha256 \
  -extfile <(printf 'subjectAltName=%s\nextendedKeyUsage=serverAuth\nkeyUsage=critical,digitalSignature\n' "$san")
rm -f "$out/$name.csr"
chmod 644 "$out/ca.pem" "$out/$name.pem"
openssl verify -CAfile "$out/ca.pem" "$out/$name.pem"
echo "CA: $out/ca.pem  broker: $out/$name.pem + $out/$name.key  SAN: $san"
