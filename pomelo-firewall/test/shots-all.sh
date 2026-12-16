#!/bin/sh
# 重新產生 shots/ 所有截圖（假資料夾 = 容器內真實 iptables 狀態；見 lab-fake.sh）
cd "$(dirname "$0")/.."
SC=/home/pake/.tmp/claude-1000/-home-pake-wm/21840f37-362f-43ef-8f1b-4aa1c1be81df/scratchpad
export FAKE_CTX="192.168.1.50,192.168.1.0/24,192.168.1.1,192.168.1.1"
D=$(date +%Y%m%d)
S=test/shot.sh
for s in green orange red risky; do STATE=$s $S 01-overview-$s; done
STATE=green $S 02-rules-list 100,126,1.5
STATE=risky $S 03-rule-detail-advice 100,126,1 400,330,1
STATE=green $S 04-edit-form-risky 100,126,1 270,97,1 350,247,0.5 type,3389,1
STATE=green $S 05-edit-form-advice-applied 100,126,1 270,97,1 350,247,0.5 type,3389,0.5 373,696,1
STATE=orange $S 06-diff-precheck-warning 100,126,1 270,97,1 343,187,0.5 700,247,0.5 type,192.168.1.50,0.5 904,767,1 990,800,1.5
STATE=orange $S 07-safety-countdown 100,126,1 270,97,1 343,187,0.5 700,247,0.5 type,192.168.1.50,0.5 904,767,1 990,800,1.5 259,259,0.5 958,670,2.5
STATE=orange $S 08-wizard-service 385,385,1
STATE=orange $S 09-basic-rules 860,250,1
STATE=green $S 10-import-export 1000,250,1
PREPARE="mkdir -p $SC/fwhome; cp $SC/import-risky.rules $SC/fwhome/pomelo-firewall-$D.rules" STATE=green $S 10-import-risk-summary 1000,250,1 540,373,1.5
STATE=green $S 11-protect 100,164,1
STATE=green $S 12-lists 100,202,1
STATE=green $S 13-log 100,240,1.5
STATE=green $S 14-backup 100,278,1
STATE=green $S 15-settings 100,324,1
STATE=green $S 16-context-menu 100,126,1 400,380,0.5,3
DARK=1 STATE=green $S 17-dark-overview
DARK=1 STATE=risky $S 18-dark-rules-advice 100,126,1 400,330,1
STATE=green $S 19-nat-readonly-docker 100,126,1 300,141,1
LANG_EN=1 STATE=green $S 20-english-overview
LANG_EN=1 STATE=risky $S 21-english-rule-advice 100,126,1 400,330,1
for l in de ru th ja; do LANGX=$l STATE=risky $S 23-lang-$l-rules 100,126,3.5; done
LANGX=de STATE=orange $S 24-lang-de-overview
STATE=green $S 22-ban-menu 100,202,1 400,200,0.5,3
