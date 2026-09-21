# Optional SoCFPGA ATF debug CLI (off by default).
# Include from platform.mk. Set SOCFPGA_CLI_SRC before include.
# Example: ENABLE_ATF_CLI=1 ATF_CLI_AT_BL2=1 ATF_CLI_AT_BL31=1
#
# SOCFPGA_CLI_NO_BL2=1  -> never add CLI to BL2 (e.g. n5x has no BL2 image)

ENABLE_ATF_CLI			?=	0
ATF_CLI_AT_BL2			?=	0
ATF_CLI_AT_BL31			?=	0
SOCFPGA_CLI_NO_BL2		?=	0

$(eval $(call assert_boolean,ENABLE_ATF_CLI))
$(eval $(call assert_boolean,ATF_CLI_AT_BL2))
$(eval $(call assert_boolean,ATF_CLI_AT_BL31))
$(eval $(call add_define,ENABLE_ATF_CLI))
$(eval $(call add_define,ATF_CLI_AT_BL2))
$(eval $(call add_define,ATF_CLI_AT_BL31))

ifeq ($(ENABLE_ATF_CLI),1)
ENABLE_CONSOLE_GETC		:=	1
ifeq ($(ATF_CLI_AT_BL2),1)
ifneq ($(SOCFPGA_CLI_NO_BL2),1)
BL2_SOURCES			+=	$(SOCFPGA_CLI_SRC)
endif
endif
ifeq ($(ATF_CLI_AT_BL31),1)
BL31_SOURCES			+=	$(SOCFPGA_CLI_SRC)
endif
endif
