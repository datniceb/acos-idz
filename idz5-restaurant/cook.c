/*
 * Клиент «повар»: получает операции, «готовит» и сообщает, что закончил.
 * Запуск: ./cook IP ПОРТ
 */
#define _POSIX_C_SOURCE 200809L
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "common.h"
#include "net.h"

int main(int argc, char **argv)
{
    if (argc != 3 || parse_port(argv[2]) < 0) {
        write_str(STDERR_FILENO, "Запуск: ./cook IP ПОРТ   (например ./cook 127.0.0.1 5000)\n");
        return 1;
    }
    catch_leave();
    static Link l;
    int id = say_hello(&l, argv[1], parse_port(argv[2]), "HELLO COOK");
    if (id < 0) return 1;
    log_event(WHO_COOK, id, "пришёл на смену (сервер %s:%s)", argv[1], argv[2]);

    char line[MSG_LEN], bye[MSG_LEN];
    int done = -1;              /* номер последней законченной операции */
    int r;
    while ((r = wait_msg(&l, line, sizeof(line), -1)) == 1) {
        int t, o, d, m, s, u;
        if (sscanf(line, "COOK %d %d %d %d %d %d", &t, &o, &d, &m, &s, &u) == 6 && m >= 0 && m < MENU_SIZE && s >= 0 && s < MENU[m].nops) {
            if (t == done) continue;    /* сервер повторил задание, которое уже сделано */
            Operation op = MENU[m].ops[s];
            log_event(WHO_COOK, id, "получил %s №%d и готовит «%s» (заказ #%d, блюдо %d: %s), шаг %d/%d — %d мин",
                      EQ_ACC[op.eq], u + 1, op.name, o + 1, d + 1, MENU[m].name, s + 1, MENU[m].nops, op.time);
            r = pause_ms(&l, (double)op.time * cfg.delay_ms, bye, sizeof(bye));
            if (r == 1) {
                log_event(WHO_COOK, id, "сервер: %s — ухожу со смены", bye);
                return 0;
            }
            if (r < 0) break;
            done = t;
            snprintf(l.alive, sizeof(l.alive), "ALIVE %d", done);
            send_srv(&l, "DONE %d", done);
            log_event(WHO_COOK, id, "закончил «%s» (заказ #%d) и освободил %s №%d", op.name, o + 1, EQ_ACC[op.eq], u + 1);
        } else if (strncmp(line, "BYE", 3) == 0) {
            log_event(WHO_COOK, id, "сервер: %s — ухожу со смены", line + 4);
            return 0;
        }
    }
    if (r == -2) {
        send_srv(&l, "LEAVE");
        log_event(WHO_COOK, id, "ушёл со смены");
    } else {
        log_event(WHO_COOK, id, "сервер не отвечает — ухожу со смены");
    }
    return 0;
}
