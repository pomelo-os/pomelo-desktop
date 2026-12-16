#include "gpu.h"
int main(int argc, char **argv) { int r = gp_cli(argc, argv); return r < 0 ? (puts("GUI not built"), 0) : r; }
