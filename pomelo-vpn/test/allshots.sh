#!/bin/bash
# 依序截所有主要畫面（Xvfb :320）
cd "$(dirname "$0")/.."
S=test/shot.sh
SCENARIO=none $S 02-overview-none
SCENARIO=orange SRV_DAYS=20 POMELO_VPN_FAKE_LANIP=192.168.1.20 $S 03-overview-orange
SCENARIO=red $S 04-overview-red
SCENARIO=soft ARGS="--page install" $S 05-install-ubuntu
SCENARIO=soft OSID=rocky OSVER=9.8 OSCODE= ARGS="--page install" $S 05-install-rocky
for n in 0 1 2 3 4 5 6 7; do SCENARIO=$([ $n = 0 ] && echo soft || echo softok) POMELO_VPN_DEMO_HOST=vpn.example.com PREPARE="export POMELO_VPN_DEMO_HOST=vpn.example.com" ARGS="--wizard-step $n" $S 1$n-wizard-step$n; done
for n in 0 1 2 3 4; do SCENARIO=green ARGS="--page openvpn --sub $n" $S 2$n-ovpn-sub$n; done
SCENARIO=ts-login ARGS="--page tailscale" $S 30-ts-login
SCENARIO=ts-run ARGS="--page tailscale" $S 31-ts-run
SCENARIO=ts-relay ARGS="--page tailscale" $S 32-ts-relay
SCENARIO=ts-run ARGS="--page tailscale --sub 1" $S 33-ts-diag
SCENARIO=green ARGS="--page settings" $S 40-settings
SCENARIO=softok ARGS="--page install" $S 50-ts-repo-modal 1053,471,1.5
SCENARIO=soft ARGS="--page install" $S 51-install-confirm 1053,147,1.5
SCENARIO=green ARGS="--page openvpn" $S 52-client-menu 600,320,2,3
SCENARIO=green ARGS="--page openvpn" $S 53-revoke-confirm 600,320,2,3 35,113,1.5
SCENARIO=ts-login ARGS="--page tailscale" $S 54-ts-login-wait 300,434,3
SCENARIO=green DARK=1 ARGS="--page overview" $S 55-dark-overview
SCENARIO=green ARGS="--page openvpn" $S 56-new-client-modal 295,248,1.5
SCENARIO=green ARGS="--page openvpn" $S 58-qr-modal 600,320,2,3 50,41,1.5 295,399,0.5 843,478,2.5
I18N=/home/pake/.tmp/claude-1000/-home-pake-wm/21840f37-362f-43ef-8f1b-4aa1c1be81df/scratchpad/vpn-check/libpomelo/i18n
for L in de ru ja en; do
	I18N=$I18N LANGX=$L SCENARIO=orange SRV_DAYS=20 POMELO_VPN_FAKE_LANIP=192.168.1.20 ARGS="--page overview" $S 6-$L-overview
	I18N=$I18N LANGX=$L SCENARIO=softok ARGS="--wizard-step 1" $S 6-$L-wizard-net
done
SCENARIO=green ARGS="--page openvpn --sub 1" $S 70-certs
SCENARIO=orange SRV_DAYS=20 LAPTOP_DAYS=10 ARGS="--page openvpn --sub 1" $S 71-certs-warn
echo ALLDONE
