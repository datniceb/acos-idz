/*
 * Клиент «наблюдатель»: показывает все события ресторана, которые присылает сервер.
 * Наблюдателей может быть сколько угодно. Запуск: ./observer IP ПОРТ
 */
#define _POSIX_C_SOURCE 200809L
#include <string.h>
#include <unistd.h>

#include "common.h"
#include "net.h"

int main(int argc, char **argv)
{
    if (argc != 3 || parse_port(argv[2]) < 0) {
        write_str(STDERR_FILENO, "Запуск: ./observer IP ПОРТ   (например ./observer 127.0.0.1 5000)\n");
        return 1;
    }
    catch_leave();
    static Link l;
    if (say_hello(&l, argv[1], parse_port(argv[2]), "HELLO OBSERVER") < 0) return 1;
    log_text("=== Наблюдатель: ресторан на сервере %s:%s ===", argv[1], argv[2]);

    char line[MSG_LEN];
    int r;
    while ((r = wait_msg(&l, line, sizeof(line), -1)) == 1) {
        if (strncmp(line, "EV ", 3) == 0) {
            log_text("%s", line + 3);
        } else if (strncmp(line, "BYE", 3) == 0) {
            log_text("Сервер: %s — наблюдатель отключается", line + 4);
            return 0;
        }
    }
    if (r == -2) {
        send_srv(&l, "LEAVE");
        log_text("Наблюдатель отключился");
    } else {
        log_text("Сервер не отвечает — наблюдатель отключается");
    }
    return 0;
}
