#define _POSIX_C_SOURCE 200809L
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "common.h"
#include "net.h"

volatile sig_atomic_t leave_now = 0;

double now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000.0 + t.tv_nsec / 1000000.0;
}

int parse_port(const char *s)
{
    int port = atoi(s);
    return (port > 0 && port < 65536) ? port : -1;
}

/* Сервер: UDP-сокет на порту port, принимает с любого адреса. Неблокирующий —
   сервер читает всё, что накопилось, и возвращается в poll */
int udp_server(int port)
{
    int sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (sock < 0) return -1;
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(port);
    if (bind(sock, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        close(sock);
        return -1;
    }
    fcntl(sock, F_SETFL, O_NONBLOCK);
    return sock;
}

/* Для проверки: UDP_LOSS=20 ./server ... — программа «теряет» 20% своих датаграмм */
static int lost_on_purpose(void)
{
    static int loss = -1;
    static unsigned seed;
    if (loss < 0) {
        loss = getenv("UDP_LOSS") ? atoi(getenv("UDP_LOSS")) : 0;
        seed = getpid();
    }
    return loss > 0 && (int)(rand_r(&seed) % 100) < loss;
}

static int send_text(int sock, const struct sockaddr_in *to, const char *fmt, va_list ap)
{
    char msg[MSG_LEN];
    int len = vsnprintf(msg, sizeof(msg), fmt, ap);
    if (len >= (int)sizeof(msg)) len = sizeof(msg) - 1;
    if (lost_on_purpose()) return 0;
    if (to != NULL)
        return sendto(sock, msg, len, 0, (const struct sockaddr *)to, sizeof(*to)) < 0 ? -1 : 0;
    return send(sock, msg, len, 0) < 0 ? -1 : 0;
}

/* Сервер: отправить строку на адрес клиента */
int send_to(int sock, const struct sockaddr_in *to, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int r = send_text(sock, to, fmt, ap);
    va_end(ap);
    return r;
}

/* Сервер: взять одну датаграмму, если есть. Длина или -1 */
int recv_from(int sock, char *buf, int size, struct sockaddr_in *from)
{
    socklen_t len = sizeof(*from);
    int n = recvfrom(sock, buf, size - 1, 0, (struct sockaddr *)from, &len);
    if (n < 0) return -1;
    buf[n] = '\0';
    if (n > 0 && buf[n - 1] == '\n') buf[n - 1] = '\0';
    return n;
}

static void on_leave(int sig)
{
    (void)sig;
    leave_now = 1;
}

/* Клиент: Ctrl+C и kill — не умирать сразу, а сказать серверу LEAVE и выйти.
   Если SIGINT уже игнорируется (клиент запущен в фоне из скрипта), оставляем как есть */
void catch_leave(void)
{
    struct sigaction sa, old;
    sa.sa_handler = on_leave;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    sigaction(SIGINT, NULL, &old);
    if (old.sa_handler != SIG_IGN) sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
}

void send_srv(Link *l, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    send_text(l->sock, NULL, fmt, ap);
    va_end(ap);
}

/* Прочитать датаграмму от сервера, если она есть. 1 — прочитали */
static int read_srv(Link *l, char *line, int size)
{
    int n = recv(l->sock, line, size - 1, MSG_DONTWAIT);
    if (n < 0) return 0;            /* в том числе ECONNREFUSED: сервер ещё не запущен */
    line[n] = '\0';
    if (n > 0 && line[n - 1] == '\n') line[n - 1] = '\0';
    l->last_heard = now_ms();
    return 1;
}

/* Клиент: создать сокет, «соединить» его с сервером (для UDP connect только запоминает
   адрес) и представиться. HELLO повторяется раз в полсекунды, пока сервер не ответит —
   датаграмма могла потеряться или сервер ещё не запущен. Возвращает номер от сервера или -1 */
int say_hello(Link *l, const char *ip, int port, const char *hello)
{
    struct sockaddr_in addr;
    char line[MSG_LEN];
    int id, said = 0;
    double t;

    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    if (inet_pton(AF_INET, ip, &addr.sin_addr) != 1) {
        write_str(STDERR_FILENO, "Ошибка: неверный IP-адрес (пример: 127.0.0.1)\n");
        return -1;
    }
    l->sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (l->sock < 0 || connect(l->sock, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        write_str(STDERR_FILENO, "Ошибка: не удалось создать сокет\n");
        return -1;
    }
    while (!leave_now) {
        send_srv(l, "%s", hello);
        double end = now_ms() + 500;
        while (!leave_now && now_ms() < end) {
            struct pollfd p = { l->sock, POLLIN, 0 };
            if (poll(&p, 1, (int)(end - now_ms()) + 1) <= 0 || !read_srv(l, line, sizeof(line))) continue;
            if (sscanf(line, "WELCOME %d %lf %d", &id, &t, &cfg.delay_ms) == 3) {
                strcpy(l->welcome, line);
                strcpy(l->alive, "ALIVE");
                l->last_sent = now_ms();
                start_clock(t);
                return id;
            }
            if (strncmp(line, "BYE", 3) == 0) {
                write_str(STDOUT_FILENO, "Сервер отказал: ");
                write_str(STDOUT_FILENO, line + 4);
                write_str(STDOUT_FILENO, "\n");
                return -1;
            }
        }
        if (!said) {
            write_str(STDOUT_FILENO, "Сервер не отвечает — жду...\n");
            said = 1;
        }
    }
    return -1;
}

/* Клиент: ждать сообщение от сервера не дольше ms (ms < 0 — сколько угодно).
   Пока ждём, каждые HEARTBEAT_MS отправляем l->alive. Ответы OK пропускаем.
   1 — пришло сообщение, 0 — время вышло, -1 — сервер давно молчит, -2 — Ctrl+C или kill */
int wait_msg(Link *l, char *line, int size, double ms)
{
    double end = now_ms() + ms;
    while (1) {
        if (leave_now) return -2;
        double now = now_ms();
        if (now - l->last_sent >= HEARTBEAT_MS) {
            send_srv(l, "%s", l->alive);
            l->last_sent = now;
        }
        if (now - l->last_heard > SERVER_TIMEOUT_MS) return -1;
        double left = l->last_sent + HEARTBEAT_MS - now;
        if (ms >= 0) {
            if (now >= end) return 0;
            if (end - now < left) left = end - now;
        }
        struct pollfd p = { l->sock, POLLIN, 0 };
        if (poll(&p, 1, (int)left + 1) > 0 && read_srv(l, line, size) && strcmp(line, "OK") != 0)
            return 1;
    }
}

/* Клиент: подождать ms («готовить», «нести заказ»), не переставая отвечать серверу.
   0 — дождались, 1 — сервер прислал BYE (текст в bye), -1 и -2 — как у wait_msg */
int pause_ms(Link *l, double ms, char *bye, int size)
{
    char line[MSG_LEN];
    double end = now_ms() + ms;
    while (now_ms() < end) {
        int r = wait_msg(l, line, sizeof(line), end - now_ms());
        if (r < 0) return r;
        if (r == 1 && strncmp(line, "BYE", 3) == 0) {
            snprintf(bye, size, "%s", line + 4);
            return 1;
        }
    }
    return 0;
}
