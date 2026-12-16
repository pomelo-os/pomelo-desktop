#!/bin/sh
. "$(dirname "$0")/gui-run.sh"
gui_xvfb
export POMELO_FAKE=four SHOTS=$HERE/shots
sh $HERE/test/fake/make-fake.sh $T/ft amd intel vm >/dev/null
gui_start
gui_shot 01-overview-one
gui_end
