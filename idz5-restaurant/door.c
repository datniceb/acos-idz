/*
 * Клиент «вход»: впускает посетителей со случайными интервалами. Каждый посетитель —
 * отдельный процесс (fork) со своим UDP-сокетом.
 * Запуск: ./door IP ПОРТ [зерно]   (зерно генератора — чтобы повторить те же заказы)
 */
#define _POSIX_C_SOURCE 200809L
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "common.h"
#include "net.h"

static const char *server_ip;
static int server_port;

static void visitor(const Order *o)
{
    static Link l;
    char hello[200], order_text[100], list[400], line[MSG_LEN], reason[300];
    int w, r;
    double t;

    signal(SIGINT, SIG_IGN);        /* Ctrl+C в окне входа не выгоняет тех, кто уже внутри */
    order_to_text(o, order_text, sizeof(order_text));
    snprintf(hello, sizeof(hello), "HELLO VISITOR %s", order_text);
    int v = say_hello(&l, server_ip, server_port, hello);
    if (v < 0) return;
    dishes_text(o, list, sizeof(list));
    log_event(WHO_VISITOR, v, "пришёл в ресторан%s, хочет заказать: %s", o->vip ? " (VIP)" : "", list);

    while ((r = wait_msg(&l, line, sizeof(line), -1)) == 1) {
        if (sscanf(line, "WAITER %d", &w) == 1) {
            log_event(WHO_VISITOR, v, "делает заказ официанту %d", w + 1);
        } else if (strcmp(line, "WAITER_LEFT") == 0) {
            log_event(WHO_VISITOR, v, "официант ушёл, не приняв заказ — снова ждёт официанта");
        } else if (sscanf(line, "SERVED %d %lf", &w, &t) == 2) {
            log_event(WHO_VISITOR, v, "получил свой заказ от официанта %d и ушёл, провёл в ресторане %.1f мин", w + 1, t);
            send_srv(&l, "LEAVE");
            return;
        } else if (sscanf(line, "CANCELLED %299[^\n]", reason) == 1) {
            log_event(WHO_VISITOR, v, "заказ отменён (%s) — ушёл без заказа", reason);
            send_srv(&l, "LEAVE");
            return;
        } else if (strncmp(line, "BYE", 3) == 0) {
            log_event(WHO_VISITOR, v, "сервер: %s — ушёл, не дождавшись заказа", line + 4);
            return;
        }
    }
    if (r == -2) {
        send_srv(&l, "LEAVE");
        log_event(WHO_VISITOR, v, "ушёл сам, не дождавшись заказа");
    } else {
        log_event(WHO_VISITOR, v, "сервер не отвечает — ушёл");
    }
}

int main(int argc, char **argv)
{
    if ((argc != 3 && argc != 4) || parse_port(argv[2]) < 0) {
        write_str(STDERR_FILENO, "Запуск: ./door IP ПОРТ [зерно]   (например ./door 127.0.0.1 5000)\n");
        return 1;
    }
    server_ip = argv[1];
    server_port = parse_port(argv[2]);
    srand(argc == 4 ? (unsigned)atoi(argv[3]) : (unsigned)(time(NULL) ^ getpid()));
    catch_leave();

    static Link l;
    char line[MSG_LEN];
    int arrived;
    if (say_hello(&l, server_ip, server_port, "HELLO DOOR") < 0) return 1;
    /* WELCOME 0 время мс всего_посетителей уже_пришло интервал_от интервал_до блюд VIP% */
    if (sscanf(l.welcome, "WELCOME %*d %*f %*d %d %d %d %d %d %d", &cfg.visitors, &arrived, &cfg.arrive_min,
               &cfg.arrive_max, &cfg.max_dishes, &cfg.vip_percent) != 6) {
        write_str(STDOUT_FILENO, "Сервер прислал непонятные параметры\n");
        return 1;
    }
    if (cfg.visitors == 0)
        log_event(WHO_DOOR, 0, "открыт: посетители приходят без ограничения, раз в %d–%d мин", cfg.arrive_min, cfg.arrive_max);
    else
        log_event(WHO_DOOR, 0, "открыт: придёт %d посетителей (уже пришло %d), раз в %d–%d мин",
                  cfg.visitors, arrived, cfg.arrive_min, cfg.arrive_max);

    int n = arrived, closed = 0, r = 0;
    while (!closed && (cfg.visitors == 0 || n < cfg.visitors)) {
        Order o;
        make_order(&o);
        pid_t pid = fork();
        if (pid == 0) {
            close(l.sock);
            visitor(&o);
            _exit(0);
        }
        if (pid < 0) write_str(STDERR_FILENO, "Ошибка: не удалось создать процесс посетителя\n");
        n++;
        while (waitpid(-1, NULL, WNOHANG) > 0) {
        }
        if (cfg.visitors > 0 && n == cfg.visitors) break;

        /* пауза до следующего посетителя; сервер может сказать CLOSE или BYE */
        double end = now_ms() + (double)rand_range(cfg.arrive_min, cfg.arrive_max) * cfg.delay_ms;
        while (!closed && now_ms() < end) {
            r = wait_msg(&l, line, sizeof(line), end - now_ms());
            if (r < 0 || (r == 1 && strncmp(line, "BYE", 3) == 0)) closed = 1;
            if (r == 1 && strcmp(line, "CLOSE") == 0) {
                log_event(WHO_DOOR, 0, "сервер: вход закрыт — новых посетителей не впускаю");
                closed = 1;
            }
        }
    }
    if (r == -2) {
        send_srv(&l, "LEAVE");
        log_event(WHO_DOOR, 0, "отключился (посетители, которые внутри, остаются)");
        return 0;
    }
    if (!closed) log_event(WHO_DOOR, 0, "впустил всех посетителей, жду, пока ресторан закроется");

    /* ждём BYE от сервера, продолжая отвечать ему и забирая ушедших посетителей */
    while (r >= 0 && !(r == 1 && strncmp(line, "BYE", 3) == 0)) {
        r = wait_msg(&l, line, sizeof(line), 500);
        while (waitpid(-1, NULL, WNOHANG) > 0) {
        }
    }
    if (r == 1) log_event(WHO_DOOR, 0, "сервер: %s — вход закрыт", line + 4);
    else if (r == -1) log_event(WHO_DOOR, 0, "сервер не отвечает — вход закрыт");
    else {
        send_srv(&l, "LEAVE");
        log_event(WHO_DOOR, 0, "отключился (посетители, которые внутри, остаются)");
        return 0;
    }
    while (wait(NULL) > 0) {
    }
    return 0;
}
