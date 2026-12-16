#!/bin/sh
export DEBIAN_FRONTEND=noninteractive
apt-get update -qq >/dev/null 2>&1; apt-get install -y -qq snmpd >/dev/null 2>&1 || { echo "INSTALL-FAIL"; exit 3; }
snmpd -V 2>&1 | sed -n 1,2p
kill $(pidof snmpd) 2>/dev/null; sleep 1
snmpd -Lf /tmp/snmpd.log -C -c /nsnmp/snmpd.conf -f &
sleep 2
c() { printf '%s\n' "$2" > /tmp/$1.cfg; out=$(/ns/test/ns-cli --snmp-v3-file /tmp/$1.cfg --snmp-port 1161 --snmp-test 127.0.0.1 2>&1 | tr '\n' ' '); echo "$1: $out"; }
c u_noauth 'user=u_noauth'
c u_md5 'user=u_md5
auth=md5
authpass=md5password1'
c u_sha1aes 'user=u_sha1aes
auth=sha
authpass=shapassword1
priv=aes
privpass=aespassword1'
c u_sha256aes 'user=u_sha256aes
auth=sha256
authpass=authpass-sha256
priv=aes
privpass=privpass-aes128'
c u_sha512aes 'user=u_sha512aes
auth=sha512
authpass=authpass-sha512
priv=aes
privpass=privpass-aes128'
c u_sha384a256 'user=u_sha384a256
auth=sha384
authpass=authpass-sha384
priv=aes256
privpass=privpass-aes256'
c u_sha512a192 'user=u_sha512a192
auth=sha512
authpass=authpass-sha512
priv=aes192
privpass=privpass-aes192'
c u_sha256aes 'user=u_sha256aes
auth=sha256
authpass=WRONGPASSWORD
priv=aes
privpass=privpass-aes128'
tail -5 /tmp/snmpd.log
