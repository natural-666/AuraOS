/* ============================================================================
 * as/crt0.c — 用户态应用入口 (_start)
 * ----------------------------------------------------------------------------
 * 内核 aura加载器 直接 jmp 到 ELF entry(本 _start), 此时 rsp 已由加载器布置为
 * 标准用户栈: [rsp]=argc, [rsp+8]=argv[] (见 aura加载器.c 的栈布局)。
 *
 * 【第一性原理·根治】argc/argv 是按【入口 rsp 的绝对位置】摆放的,
 * 所以读取它们的代码绝不能改动 rsp。普通 C 函数 GCC 会插栈帧调整 —— 实测
 * 生成的 prologue 是 `push %rax; pop %rax; sub $8,%rsp`, 把 rsp 下移 8 字节,
 * 于是 `mov (%rsp),%rdi` 读到的是 argc 下方那一格(加载器已把整段用户栈清零
 * ⇒ 恒为 0): 所有应用实际收到的 argc 恒 0, argv 还指回 argc 自身。
 *
 * 这正是"注册模式(register-only)永不生效"的根因: 窗口管理服务 main 里
 * `register_only = (argc > 0 && argv[0] && strcmp(argv[0],"register-only")==0)`
 * 因 argc==0 恒为假 ⇒ 服务走 `for(;;) task_yield();` 驻留死循环 ⇒ 终端 cmd_gui
 * 卡在第①步, 桌面永远拉不起来。busybox 的 applet 选择(argv[1])同理全废。
 *
 * 修法: naked —— 不生成任何 prologue, 入口 rsp 原样可用。
 * 加载器保证入口 rsp 16 字节对齐; `call main` 压返回地址后 main 入口为
 * rsp%16==8, 恰是 SysV AMD64 ABI 规定值, 无需再手动对齐。
 * 符号取址一律 movabsq(R_X86_64_64, 全宽绝对) —— 与 -mcmodel=large 一致,
 * 基址/尺寸无关, 不依赖加载器的 32 位重定位补丁。
 * ==========================================================================*/

extern int main(int argc, char **argv);
extern void exit_app(int code);

__attribute__((naked)) void _start(void) {
    __asm__ __volatile__(
        "xorl    %%ebp, %%ebp\n"      /* 栈回溯终止(干净起点) */
        "movq    (%%rsp), %%rdi\n"    /* argc = [rsp] */
        "leaq    8(%%rsp), %%rsi\n"   /* argv = rsp + 8 */
        "movabsq $main, %%rax\n"
        "call    *%%rax\n"            /* main(argc, argv) */
        "movl    %%eax, %%edi\n"      /* 退出码 */
        "movabsq $exit_app, %%rax\n"
        "call    *%%rax\n"            /* AURA_SYS_EXIT */
        "1:\n"
        "hlt\n"
        "jmp     1b\n"
        ::: "memory");
}