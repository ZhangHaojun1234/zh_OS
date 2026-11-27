/* cmd_desktop.c - M51：从 Shell 进入图形桌面 */

#include "cmd_desktop.h"

#include "shell.h"
#include "../gui/desktop.h"

int cmd_desktop(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    desktop_run();
    info("desktop: back to the text shell");
    return SHELL_CONTINUE;
}
