/*
 * Клиент «официант»: принимает заказы у посетителей и разносит собранные заказы.
 * Запуск: ./waiter IP ПОРТ
 */
#define _POSIX_C_SOURCE 200809L
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "common.h"
#include "net.h"

static Link l;
static int id;
static int done = -1;           /* номер последнего выполненного задания */

/* Сообщения, которые не задания: кухня приняла заказ или очередь кухни полна.
   0 — разобрали, 1 — BYE */
static int info(const char *line)
{
    int v;
    if (sscanf(line, "HOLD %d", &v) == 1)
        log_event(WHO_WAITER, id, "очередь заказов кухни заполнена — ждёт у раздачи с заказом #%d", v + 1);
    else if (sscanf(line, "PASSED %d", &v) == 1)
        log_event(WHO_WAITER, id, "передал заказ #%d на кухню", v + 1);
    else if (strncmp(line, "BYE", 3) == 0) {
        log_event(WHO_WAITER, id, "сервер: %s — ухожу со смены", line + 4);
        return 1;
    }
    return 0;
}

/* Подождать minutes модельных минут, разбирая то, что присылает сервер.
   0 — дождались, 1 — BYE, -1/-2 — как у wait_msg */
static int busy(int minutes)
{
    char line[MSG_LEN];
    double end = now_ms() + (double)minutes * cfg.delay_ms;
    while (now_ms() < end) {
        int r = wait_msg(&l, line, sizeof(line), end - now_ms());
        if (r < 0) return r;
        if (r == 1 && info(line)) return 1;
    }
    return 0;
}

/* Задание выполнено: сообщаем серверу (и повторяем номер в каждом ALIVE) */
static void report(const char *word, int t)
{
    done = t;
    snprintf(l.alive, sizeof(l.alive), "ALIVE %d", done);
    send_srv(&l, "%s %d", word, t);
}

int main(int argc, char **argv)
{
    if (argc != 3 || parse_port(argv[2]) < 0) {
        write_str(STDERR_FILENO, "Запуск: ./waiter IP ПОРТ   (например ./waiter 127.0.0.1 5000)\n");
        return 1;
    }
    catch_leave();
    id = say_hello(&l, argv[1], parse_port(argv[2]), "HELLO WAITER");
    if (id < 0) return 1;
    log_event(WHO_WAITER, id, "пришёл на смену (сервер %s:%s)", argv[1], argv[2]);

    char line[MSG_LEN], list[400];
    int r;
    while ((r = wait_msg(&l, line, sizeof(line), -1)) == 1) {
        int t, v, m, pos;
        Order o;
        if (sscanf(line, "TAKE %d %d %d %n", &t, &v, &m, &pos) == 3 && order_from_text(line + pos, &o) == 0) {
            if (t == done) continue;
            log_event(WHO_WAITER, id, "подошёл к посетителю %d и принимает заказ", v + 1);
            r = busy(m);
            if (r != 0) break;
            dishes_text(&o, list, sizeof(list));
            log_event(WHO_WAITER, id, "принял заказ #%d%s: %s", v + 1, o.vip ? " (VIP)" : "", list);
            report("TAKEN", t);
        } else if (sscanf(line, "DELIVER %d %d %d", &t, &v, &m) == 3) {
            if (t == done) continue;
            log_event(WHO_WAITER, id, "забрал заказ #%d из зоны готовых блюд и несёт посетителю %d", v + 1, v + 1);
            r = busy(m);
            if (r != 0) break;
            log_event(WHO_WAITER, id, "выдал заказ #%d посетителю %d", v + 1, v + 1);
            report("DELIVERED", t);
        } else if (info(line)) {
            return 0;
        }
    }
    if (r == 1) return 0;
    if (r == -2) {
        send_srv(&l, "LEAVE");
        log_event(WHO_WAITER, id, "ушёл со смены");
    } else {
        log_event(WHO_WAITER, id, "сервер не отвечает — ухожу со смены");
    }
    return 0;
}
