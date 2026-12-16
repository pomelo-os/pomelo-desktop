#!/bin/bash
cd "$(dirname "$0")/.."
S=test/shot.sh
SCENARIO=softok ARGS="--page install" $S 50-ts-repo-modal 1053,471,1.5
SCENARIO=soft ARGS="--page install" $S 51-install-confirm 1053,147,1.5
SCENARIO=ts-login ARGS="--page tailscale" $S 54-ts-login-wait 300,434,3
SCENARIO=green ARGS="--page openvpn" $S 58-qr-modal 600,320,2,3 50,41,1.5 295,399,0.5 843,478,2.5
echo EXTRADONE
