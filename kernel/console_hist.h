/* console_hist.h - read_line_with_history() 的声明 */

#ifndef ZH_OS_KERNEL_CONSOLE_HIST_H
#define ZH_OS_KERNEL_CONSOLE_HIST_H

#include <stdint.h>

/*
 * 与 console.h 的 read_line() 行为一致（提示、逐字符回显、退格、回车），
 * 额外支持上下方向键浏览命令历史。原 read_line / read_password 原样保留，
 * 登录界面与密码输入仍走原函数，本函数只供 Shell 使用。
 */
char *read_line_with_history(const char *prompt);

/* [ADD] M36：Tab 补全的回调。参数：
 *   line/len  —— 当前输入（只补第一个词，含空格的输入由回调自行忽略）
 *   out       —— 补全后的整行（以 '\0' 结尾）
 *   out_sz    —— out 的容量
 *   ambiguous —— 命中多个时置 1，并且回调自己负责把候选列表打印出来
 * 返回 1 表示 out 可用（唯一命中），0 表示没补上。 */
typedef int (*console_completer_t)(const char *line, uint32_t len, char *out,
                                   uint32_t out_sz, int *ambiguous);

void console_hist_set_completer(console_completer_t fn);

#endif /* ZH_OS_KERNEL_CONSOLE_HIST_H */
