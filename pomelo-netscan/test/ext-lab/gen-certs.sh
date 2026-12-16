#!/bin/sh
# 產生靶場憑證：bad＝已過期的自簽憑證；good＝有效的自簽憑證（含 IP SAN）。只用 openssl 命令列。
set -e
D=$(cd "$(dirname "$0")" && pwd)/certs
mkdir -p "$D/ca/newcerts"
cd "$D"
: > ca/index.txt; echo 01 > ca/serial
cat > ca/ca.cnf <<CNF
[ca]
default_ca = CA_default
[CA_default]
dir = $D/ca
database = \$dir/index.txt
new_certs_dir = \$dir/newcerts
serial = \$dir/serial
default_md = sha256
policy = pol
unique_subject = no
copy_extensions = none
[pol]
commonName = supplied
[req]
distinguished_name = dn
prompt = no
[dn]
CN = localhost
CNF
openssl req -newkey rsa:2048 -nodes -keyout bad.key -out bad.csr -subj /CN=localhost 2>/dev/null
openssl ca -batch -config ca/ca.cnf -selfsign -keyfile bad.key -in bad.csr -out bad.crt -startdate 20200101000000Z -enddate 20200102000000Z -notext 2>/dev/null
openssl req -x509 -newkey rsa:2048 -nodes -keyout good.key -out good.crt -days 365 -subj /CN=localhost -addext "subjectAltName=IP:127.0.0.1,DNS:localhost" 2>/dev/null
chmod 644 *.key
echo "certs ok: $(openssl x509 -in bad.crt -noout -enddate) / $(openssl x509 -in good.crt -noout -enddate)"
