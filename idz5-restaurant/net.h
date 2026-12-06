/* Сеть по UDP: одно сообщение — одна датаграмма с текстовой строкой */
#ifndef NET_H
#define NET_H

#include <netinet/in.h>
#include <signal.h>

#define MSG_LEN 1024
#define HEARTBEAT_MS      500   /* клиент напоминает о себе серверу дважды в секунду */
#define CLIENT_TIMEOUT_MS 3000  /* клиент молчит 3 с — сервер считает, что он ушёл */
#define SERVER_TIMEOUT_MS 5000  /* сервер молчит 5 с — клиент считает, что сервера нет */

/* Клиентская сторона: сокет, соединённый с сервером */
typedef struct {
    int sock;
    double last_heard;          /* когда сервер последний раз что-то присылал, мс */
    double last_sent;           /* когда последний раз отправляли ALIVE, мс */
    char alive[64];             /* что отправлять раз в секунду */
    char welcome[MSG_LEN];      /* ответ сервера на HELLO */
} Link;

extern volatile sig_atomic_t leave_now;

double now_ms(void);
int parse_port(const char *s);
int udp_server(int port);
int send_to(int sock, const struct sockaddr_in *to, const char *fmt, ...);
int recv_from(int sock, char *buf, int size, struct sockaddr_in *from);
void catch_leave(void);
int say_hello(Link *l, const char *ip, int port, const char *hello);
void send_srv(Link *l, const char *fmt, ...);
int wait_msg(Link *l, char *line, int size, double ms);
int pause_ms(Link *l, double ms, char *bye, int size);

#endif
