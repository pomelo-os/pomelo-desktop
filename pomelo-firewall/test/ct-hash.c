#include "fw.h"
int main(int c, char **v) { FwSnap s; if (fw_read_snapshot(&s)) return 1; FwChain *ch = fw_snap_chain(&s, atoi(v[1]) == 6, v[2], v[3]); if (!ch) return 2; printf("%016llx\n", (unsigned long long)ch->hash); return 0; }
