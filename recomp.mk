# The win64 target's build rules moved to win64/win64.mk. Game projects that include this file keep
# working; new projects include $(FW)/win64/win64.mk. Likewise runtime/, a link to win64/runtime/, is for game
# projects whose Makefiles name $(FW)/runtime (in their own GEN_CFLAGS, say).
include $(FW)/win64/win64.mk
