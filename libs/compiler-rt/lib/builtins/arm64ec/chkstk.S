/* ARM64EC uses the same stack-probe helper as AArch64, with a different
 * symbol name (__chkstk_arm64ec, selected by __arm64ec__). */
#include "../aarch64/chkstk.S"
