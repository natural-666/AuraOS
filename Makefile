# ============================================================================
# AuraOS 顶层构建入口
# ----------------------------------------------------------------------------
#   make            一键构建：应用 → 终端 → 桌面 → 内核 → ISO
#   make apps       只构建用户态应用（.aua）
#   make terminal   只构建终端
#   make desktop    只构建 Rust 桌面（需要 cargo）
#   make kernel     只编译内核
#   make iso        只打包 ISO（前提：应用/内核已构建）
#   make test       调度器冒烟测试（用户态，不需要虚拟机）
#   make clean      清理构建产物
#   make help       显示本帮助
#
# 依赖：gcc / ld / make；ISO 另需 xorriso、mtools、grub-mkrescue。
# ============================================================================

.PHONY: all apps terminal desktop kernel iso test clean help

all:
	@bash scripts/build_all.sh

apps:
	$(MAKE) -C 用户态源码

terminal:
	@bash 命令行源码/build.sh

desktop:
	@bash 用户态源码/build_aura2.sh

kernel:
	$(MAKE) -C 内核源码

iso:
	@MINI_GUI=1 MINI_GUI_EXTRA= $(MAKE) -C 内核源码 iso
	@ls -lh 内核源码/AuraOS生成/AuraOS.iso

test:
	@bash tests/run_scheduler.sh

clean:
	# 清理范围要覆盖全部产物类型：只删 *.o 会留下 *.elf / *.aua / *.hdun，
	# 于是 `make clean` 之后树里仍有二进制，打包时容易误带进去。
	@rm -rf 内核源码/AuraOS生成 内核源码/build 内核源码/iso run 内核源码/.cache
	@find 用户态源码 命令行源码 -type f \
	    \( -name '*.o' -o -name '*.d' -o -name '*.elf' -o -name '*.aua' \
	       -o -name '*.hdun' -o -name '*.map' \) -delete 2>/dev/null || true
	@rm -f compile_commands.json 内核源码/compile_commands.json
	@echo "已清理构建产物（内核 + 用户态 + 终端 + 编译数据库）"

help:
	@sed -n '2,16p' Makefile | sed 's/^# \{0,1\}//'
