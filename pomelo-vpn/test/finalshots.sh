#!/bin/bash
cd "$(dirname "$0")/.."
S=test/shot.sh
SCENARIO=green ARGS="--page overview" $S 01-overview-green
for n in 0 1 2 3 4; do SCENARIO=green ARGS="--page openvpn --sub $n" $S 2$n-ovpn-sub$n; done
SCENARIO=green DARK=1 ARGS="--page overview" $S 55-dark-overview
SCENARIO=green ARGS="--page openvpn" $S 52-client-menu 600,320,2,3
SCENARIO=green ARGS="--page openvpn" $S 53-revoke-confirm 600,320,2,3 35,113,1.5
SCENARIO=green ARGS="--page openvpn" $S 56-new-client-modal 295,248,1.5
SCENARIO=green ARGS="--page openvpn" $S 58-qr-modal 600,320,2,3 50,41,1.5 295,399,0.5 843,478,2.5
I18N=/home/pake/.tmp/claude-1000/-home-pake-wm/21840f37-362f-43ef-8f1b-4aa1c1be81df/scratchpad/vpn-check/libpomelo/i18n
for L in de ru; do I18N=$I18N LANGX=$L SCENARIO=orange SRV_DAYS=20 POMELO_VPN_FAKE_LANIP=192.168.1.20 ARGS="--page overview" $S 6-$L-overview; done
echo FINALDONE
