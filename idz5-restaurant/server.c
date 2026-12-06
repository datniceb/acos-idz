/*
 * Сервер — кухня ресторана: зал, очередь заказов кухни, очередь поваров, оборудование,
 * зона готовых блюд и координатор. Клиенты (повара, официанты, посетители, вход,
 * наблюдатели) присылают датаграммы на один UDP-сокет; клиента сервер узнаёт по адресу.
 *
 * Запуск: ./server ПОРТ
 */
#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "common.h"
#include "net.h"

#define MAX_CLIENTS (MAX_VISITORS + 2 * MAX_STAFF + 30)
#define QUEUE_SIZE  (MAX_VISITORS * MAX_DISHES)

enum { R_COOK, R_WAITER, R_VISITOR, R_DOOR, R_OBSERVER };

typedef struct {
    int used;
    struct sockaddr_in addr;
    int role, id;
    double last_heard;
    char welcome[200];
    int task;                   /* номер задания, которое клиент ещё не подтвердил, или -1 */
    char task_msg[200];         /* это задание — повторяем, пока не подтвердит */
    char final_msg[300];        /* посетителю: SERVED или CANCELLED — повторяем, пока не уйдёт */
} Client;

static Client cl[MAX_CLIENTS];
static int sock;
static int next_task = 0;

typedef struct {
    int item[QUEUE_SIZE];
    int len;
} Queue;

static Queue hall;              /* посетители ждут официанта */
static Queue pass;              /* принятые заказы ждут места в очереди кухни */
static Queue kitchen;           /* очередь заказов кухни */
static Queue ops;               /* очередь поваров: заказ*MAX_DISHES + блюдо */
static Queue ready;             /* собранные заказы */

enum { V_HALL, V_ORDERING, V_IN_WORK, V_DONE };
static Order orders[MAX_VISITORS];
static int vis_client[MAX_VISITORS];
static int vis_state[MAX_VISITORS];
static double vis_arrive[MAX_VISITORS];

static int cook_client[MAX_STAFF], cook_busy[MAX_STAFF], cook_order[MAX_STAFF], cook_dish[MAX_STAFF], cook_unit[MAX_STAFF];
static int cook_ops[MAX_STAFF], cook_minutes[MAX_STAFF], cook_seen[MAX_STAFF];

enum { W_FREE, W_TAKING, W_DELIVERING };
static int waiter_client[MAX_STAFF], waiter_state[MAX_STAFF], waiter_order[MAX_STAFF], waiter_hold[MAX_STAFF];
static int waiter_taken[MAX_STAFF], waiter_delivered[MAX_STAFF], waiter_seen[MAX_STAFF];

static int unit_cook[EQ_TYPES][MAX_UNITS];
static int zone_used = 0, zone_reserved = 0;
static int door_client = -1;
static int next_cook = 0, next_waiter = 0;

static int arrived = 0, finished = 0;
static int served = 0, cancelled = 0, left_early = 0;
static double total_time = 0;
static int dishes_done = 0, ops_done = 0, violations = 0;
static int closed = 0, stop_now = 0;

static volatile sig_atomic_t ctrl_c = 0;

static void on_sigint(int sig)
{
    (void)sig;
    ctrl_c++;
}

static void q_push(Queue *q, int x)
{
    q->item[q->len++] = x;
}

static void q_push_front(Queue *q, int x)
{
    memmove(q->item + 1, q->item, q->len * sizeof(int));
    q->item[0] = x;
    q->len++;
}

static int q_remove(Queue *q, int i)
{
    int x = q->item[i];
    memmove(q->item + i, q->item + i + 1, (q->len - i - 1) * sizeof(int));
    q->len--;
    return x;
}


static void send_cl(int c, const char *fmt, ...)
{
    char msg[MSG_LEN];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    if (c >= 0 && cl[c].used) send_to(sock, &cl[c].addr, "%s", msg);
}

/* Строка — в терминал, в журнал и всем наблюдателям */
static void show(const char *line)
{
    log_text("%s", line);
    for (int c = 0; c < MAX_CLIENTS; c++)
        if (cl[c].used && cl[c].role == R_OBSERVER)
            send_cl(c, "EV %s", line);
}

static void event(int who, int id, const char *fmt, ...)
{
    char name[64], msg[800], line[MSG_LEN - 10];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    who_name(who, id, name, sizeof(name));
    snprintf(line, sizeof(line), "[%6.1f мин] %s: %s", model_time(), name, msg);
    show(line);
}

static void text(const char *fmt, ...)
{
    char line[MSG_LEN - 10];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    show(line);
}

static void violation(const char *what, int id)
{
    violations++;
    event(WHO_REST, 0, "ОШИБКА: нарушен инвариант — %s (%d)", what, id + 1);
}

static int count_role(int role)
{
    int n = 0;
    for (int c = 0; c < MAX_CLIENTS; c++)
        if (cl[c].used && cl[c].role == role) n++;
    return n;
}

/* Дать клиенту задание. Номер задания клиент вернёт, когда выполнит (DONE/TAKEN/DELIVERED
   или в ALIVE), а до тех пор задание повторяется в ответ на каждый его ALIVE */
static void give_task(int c, const char *what, const char *args)
{
    cl[c].task = next_task++;
    snprintf(cl[c].task_msg, sizeof(cl[c].task_msg), "%s %d %s", what, cl[c].task, args);
    send_cl(c, "%s", cl[c].task_msg);
}


enum { F_SERVED, F_CANCELLED, F_LEFT };
static void finish_visitor(int v, int how)
{
    vis_state[v] = V_DONE;
    finished++;
    if (how == F_SERVED) served++;
    else if (how == F_CANCELLED) cancelled++;
    else left_early++;
}

static void close_intake(const char *why)
{
    if (closed) return;
    closed = 1;
    event(WHO_REST, 0, "%s", why);
    if (door_client >= 0) send_cl(door_client, "CLOSE");
}


static int free_unit(int eq)
{
    for (int u = 0; u < cfg.equipment[eq]; u++)
        if (unit_cook[eq][u] < 0) return u;
    return -1;
}

static void cook_done(int c)
{
    if (!cook_busy[c]) return;
    int o = cook_order[c], d = cook_dish[c], u = cook_unit[c];
    Dish *dish = &orders[o].dish[d];
    const MenuDish *md = &MENU[dish->menu];
    Operation op = md->ops[dish->step];

    if (unit_cook[op.eq][u] != c) violation("оборудование во время готовки занял другой повар", c);
    unit_cook[op.eq][u] = -1;
    cook_busy[c] = 0;
    cook_ops[c]++;
    cook_minutes[c] += op.time;
    ops_done++;
    event(WHO_COOK, c, "закончил «%s» (заказ #%d, блюдо %d: %s) и освободил %s №%d",
          op.name, o + 1, d + 1, md->name, EQ_ACC[op.eq], u + 1);

    dish->step++;
    if (dish->step < md->nops) {
        q_push(&ops, o * MAX_DISHES + d);
        event(WHO_COORD, 0, "«%s» (заказ #%d, блюдо %d: %s) — в очередь поваров", md->ops[dish->step].name, o + 1, d + 1, md->name);
        return;
    }
    zone_used++;
    orders[o].ready++;
    dishes_done++;
    event(WHO_COORD, 0, "блюдо %d заказа #%d «%s» готово → зона готовых блюд (%d/%d); сборка заказа #%d: %d из %d блюд",
          d + 1, o + 1, md->name, zone_used, cfg.cap_ready, o + 1, orders[o].ready, orders[o].ndishes);
    if (zone_used > cfg.cap_ready) violation("в зоне готовых блюд больше блюд, чем мест", o);
    if (orders[o].ready == orders[o].ndishes) {
        event(WHO_COORD, 0, "заказ #%d собран и ждёт официанта", o + 1);
        q_push(&ready, o);
    }
}

/* Свободным поварам — самую приоритетную операцию из тех, для которых свободно оборудование */
static void give_cooks_work(void)
{
    int first = next_cook;
    for (int k = 0; k < MAX_STAFF; k++) {
        int c = (first + k) % MAX_STAFF;
        if (cook_client[c] < 0 || cook_busy[c]) continue;
        int best = -1;
        for (int i = 0; i < ops.len; i++) {
            int o = ops.item[i] / MAX_DISHES, d = ops.item[i] % MAX_DISHES;
            const Dish *dish = &orders[o].dish[d];
            if (free_unit(MENU[dish->menu].ops[dish->step].eq) < 0) continue;
            if (best < 0) {
                best = i;
            } else {
                int b = ops.item[best] / MAX_DISHES;
                if (order_before(o, orders[o].vip, b, orders[b].vip)) best = i;
            }
        }
        if (best < 0) return;

        int x = q_remove(&ops, best);
        int o = x / MAX_DISHES, d = x % MAX_DISHES;
        const Dish *dish = &orders[o].dish[d];
        const MenuDish *md = &MENU[dish->menu];
        Operation op = md->ops[dish->step];
        int u = free_unit(op.eq);
        unit_cook[op.eq][u] = c;
        cook_busy[c] = 1;
        cook_order[c] = o;
        cook_dish[c] = d;
        cook_unit[c] = u;
        next_cook = (c + 1) % MAX_STAFF;
        char args[100];
        snprintf(args, sizeof(args), "%d %d %d %d %d", o, d, dish->menu, dish->step, u);
        give_task(cook_client[c], "COOK", args);
        event(WHO_COOK, c, "получил %s №%d и начал «%s» (заказ #%d, блюдо %d: %s), шаг %d/%d — %d мин",
              EQ_ACC[op.eq], u + 1, op.name, o + 1, d + 1, md->name, dish->step + 1, md->nops, op.time);
    }
}


static void start_order(int o)
{
    Order *ord = &orders[o];
    zone_reserved += ord->ndishes;
    event(WHO_COORD, 0, "заказ #%d%s взят в работу, в зоне готовых блюд забронировано %d/%d мест",
          o + 1, ord->vip ? " (VIP)" : "", zone_reserved, cfg.cap_ready);
    for (int i = 0; i < ord->ndishes; i++) {
        const MenuDish *md = &MENU[ord->dish[i].menu];
        for (int j = 0; j < md->nops; j++)
            event(WHO_COORD, 0, "  создана операция: блюдо %d «%s», шаг %d — %s (%s, %d мин)",
                  i + 1, md->name, j + 1, md->ops[j].name, EQ_NAME[md->ops[j].eq], md->ops[j].time);
        event(WHO_COORD, 0, "  «%s» (заказ #%d, блюдо %d: %s) — в очередь поваров", md->ops[0].name, o + 1, i + 1, md->name);
        q_push(&ops, o * MAX_DISHES + i);
    }
}

static int holder(int o)
{
    for (int w = 0; w < MAX_STAFF; w++)
        if (waiter_client[w] >= 0 && waiter_hold[w] == o) return w;
    return -1;
}

/* Заказы из-под раздачи — в очередь кухни, из очереди кухни — в работу. 1 — что-то поменялось */
static int coordinator_step(void)
{
    int changed = 0;
    while (pass.len > 0 && kitchen.len < cfg.cap_orders) {
        int o = q_remove(&pass, 0);
        q_push(&kitchen, o);
        int w = holder(o);
        if (w >= 0) {
            waiter_hold[w] = -1;
            send_cl(waiter_client[w], "PASSED %d", o);
            event(WHO_WAITER, w, "передал заказ #%d на кухню (очередь заказов %d/%d)", o + 1, kitchen.len, cfg.cap_orders);
        } else {
            event(WHO_COORD, 0, "заказ #%d, оставленный у раздачи, принят на кухню (очередь заказов %d/%d)", o + 1, kitchen.len, cfg.cap_orders);
        }
        changed = 1;
    }
    while (kitchen.len > 0) {
        int best = 0;
        for (int i = 1; i < kitchen.len; i++) {
            int a = kitchen.item[i], b = kitchen.item[best];
            if (order_before(a, orders[a].vip, b, orders[b].vip)) best = i;
        }
        int o = kitchen.item[best];
        const char *why = check_order(&orders[o]);
        if (why != NULL) {
            q_remove(&kitchen, best);
            event(WHO_COORD, 0, "заказ #%d невыполним: %s. Заказ отменён", o + 1, why);
            if (vis_client[o] >= 0) {
                snprintf(cl[vis_client[o]].final_msg, sizeof(cl[0].final_msg), "CANCELLED %s", why);
                send_cl(vis_client[o], "%s", cl[vis_client[o]].final_msg);
                event(WHO_VISITOR, o, "ушёл без заказа");
            }
            finish_visitor(o, F_CANCELLED);
            changed = 1;
            continue;
        }
        /* места бронируются сразу под все блюда заказа, иначе зона может забиться
           блюдами недоделанных заказов */
        if (zone_reserved + orders[o].ndishes > cfg.cap_ready) {
            if (!orders[o].said_waiting) {
                orders[o].said_waiting = 1;
                event(WHO_COORD, 0, "заказ #%d ждёт: в зоне готовых блюд нет места (%d + %d > %d)",
                      o + 1, zone_reserved, orders[o].ndishes, cfg.cap_ready);
            }
            break;
        }
        q_remove(&kitchen, best);
        start_order(o);
        changed = 1;
    }
    return changed;
}


static void waiter_took(int w)
{
    if (waiter_state[w] != W_TAKING) return;
    int v = waiter_order[w];
    waiter_state[w] = W_FREE;
    if (vis_client[v] < 0) {
        event(WHO_WAITER, w, "принял заказ, но посетитель %d уже ушёл", v + 1);
        finish_visitor(v, F_LEFT);
        return;
    }
    char list[400];
    dishes_text(&orders[v], list, sizeof(list));
    waiter_taken[w]++;
    vis_state[v] = V_IN_WORK;
    event(WHO_WAITER, w, "принял заказ #%d у посетителя %d%s: %s", v + 1, v + 1, orders[v].vip ? " (VIP)" : "", list);
    if (kitchen.len < cfg.cap_orders && pass.len == 0) {
        q_push(&kitchen, v);
        send_cl(waiter_client[w], "PASSED %d", v);
        event(WHO_WAITER, w, "передал заказ #%d на кухню (очередь заказов %d/%d)", v + 1, kitchen.len, cfg.cap_orders);
    } else {
        /* очередь кухни полна: официант ждёт у раздачи, но может разносить заказы */
        q_push(&pass, v);
        waiter_hold[w] = v;
        send_cl(waiter_client[w], "HOLD %d", v);
        event(WHO_WAITER, w, "очередь заказов кухни заполнена (%d/%d), ждёт у раздачи с заказом #%d",
              kitchen.len, cfg.cap_orders, v + 1);
    }
}

static void waiter_gave(int w)
{
    if (waiter_state[w] != W_DELIVERING) return;
    int o = waiter_order[w];
    waiter_state[w] = W_FREE;
    zone_used -= orders[o].ndishes;
    zone_reserved -= orders[o].ndishes;
    if (orders[o].ready != orders[o].ndishes) violation("заказ выдан не готовым", o);
    if (vis_client[o] < 0) {
        event(WHO_WAITER, w, "принёс заказ #%d, но посетитель %d уже ушёл", o + 1, o + 1);
        finish_visitor(o, F_LEFT);
        return;
    }
    double t = model_time() - vis_arrive[o];
    waiter_delivered[w]++;
    total_time += t;
    event(WHO_WAITER, w, "выдал заказ #%d посетителю %d", o + 1, o + 1);
    snprintf(cl[vis_client[o]].final_msg, sizeof(cl[0].final_msg), "SERVED %d %.1f", w, t);
    send_cl(vis_client[o], "%s", cl[vis_client[o]].final_msg);
    event(WHO_VISITOR, o, "получил свой заказ #%d и ушёл, провёл в ресторане %.1f мин", o + 1, t);
    finish_visitor(o, F_SERVED);
}

/* Свободным официантам — сначала разносить собранные заказы, потом подходить к посетителям */
static void give_waiters_work(void)
{
    char args[200];
    int first = next_waiter;
    for (int k = 0; k < MAX_STAFF; k++) {
        int w = (first + k) % MAX_STAFF;
        if (waiter_client[w] < 0 || waiter_state[w] != W_FREE) continue;
        if (ready.len > 0) {
            next_waiter = (w + 1) % MAX_STAFF;
            int o = q_remove(&ready, 0);
            waiter_state[w] = W_DELIVERING;
            waiter_order[w] = o;
            snprintf(args, sizeof(args), "%d %d", o, cfg.deliver_time);
            give_task(waiter_client[w], "DELIVER", args);
            event(WHO_WAITER, w, "забрал заказ #%d из зоны готовых блюд и несёт посетителю %d", o + 1, o + 1);
        } else if (waiter_hold[w] < 0 && hall.len > 0) {
            next_waiter = (w + 1) % MAX_STAFF;
            int v = q_remove(&hall, 0);
            char order_text[100];
            order_to_text(&orders[v], order_text, sizeof(order_text));
            waiter_state[w] = W_TAKING;
            waiter_order[w] = v;
            vis_state[v] = V_ORDERING;
            snprintf(args, sizeof(args), "%d %d %s", v, cfg.take_time, order_text);
            give_task(waiter_client[w], "TAKE", args);
            send_cl(vis_client[v], "WAITER %d", w);
            event(WHO_WAITER, w, "подошёл к посетителю %d и принимает заказ", v + 1);
        }
    }
}


static int free_slot(int *client_of)
{
    for (int i = 0; i < MAX_STAFF; i++)
        if (client_of[i] < 0) return i;
    return -1;
}

static int new_client(const struct sockaddr_in *from, int role, int id)
{
    for (int c = 0; c < MAX_CLIENTS; c++) {
        if (!cl[c].used) {
            memset(&cl[c], 0, sizeof(cl[c]));
            cl[c].used = 1;
            cl[c].addr = *from;
            cl[c].role = role;
            cl[c].id = id;
            cl[c].task = -1;
            cl[c].last_heard = now_ms();
            return c;
        }
    }
    return -1;
}

static void welcome(int c, const char *extra)
{
    snprintf(cl[c].welcome, sizeof(cl[c].welcome), "WELCOME %d %.3f %d%s", cl[c].id, model_time(), cfg.delay_ms, extra);
    send_cl(c, "%s", cl[c].welcome);
}

/* HELLO с нового адреса */
static void hello(const struct sockaddr_in *from, const char *msg)
{
    if (strcmp(msg, "HELLO COOK") == 0) {
        int id = free_slot(cook_client);
        int c = id < 0 ? -1 : new_client(from, R_COOK, id);
        if (c < 0) {
            send_to(sock, from, "BYE поваров уже слишком много");
            return;
        }
        cook_client[id] = c;
        cook_busy[id] = 0;
        cook_seen[id] = 1;
        welcome(c, "");
        event(WHO_COOK, id, "пришёл на смену (поваров на кухне: %d)", count_role(R_COOK));
    } else if (strcmp(msg, "HELLO WAITER") == 0) {
        int id = free_slot(waiter_client);
        int c = id < 0 ? -1 : new_client(from, R_WAITER, id);
        if (c < 0) {
            send_to(sock, from, "BYE официантов уже слишком много");
            return;
        }
        waiter_client[id] = c;
        waiter_state[id] = W_FREE;
        waiter_hold[id] = -1;
        waiter_seen[id] = 1;
        welcome(c, "");
        event(WHO_WAITER, id, "пришёл на смену (официантов в зале: %d)", count_role(R_WAITER));
    } else if (strncmp(msg, "HELLO VISITOR ", 14) == 0) {
        Order o;
        if (closed || (cfg.visitors > 0 && arrived >= cfg.visitors) || arrived == MAX_VISITORS) {
            send_to(sock, from, "BYE вход закрыт");
            return;
        }
        if (order_from_text(msg + 14, &o) < 0) {
            send_to(sock, from, "BYE непонятный заказ");
            return;
        }
        int c = new_client(from, R_VISITOR, arrived);
        if (c < 0) {
            send_to(sock, from, "BYE в ресторане нет мест");
            return;
        }
        int v = arrived++;
        orders[v] = o;
        vis_client[v] = c;
        vis_state[v] = V_HALL;
        vis_arrive[v] = model_time();
        welcome(c, "");
        q_push(&hall, v);
        event(WHO_VISITOR, v, "пришёл в ресторан%s и ждёт официанта (ждут в зале: %d)", o.vip ? " (VIP)" : "", hall.len);
        if (cfg.visitors > 0 && arrived == cfg.visitors) {
            char why[100];
            snprintf(why, sizeof(why), "вход закрыт: пришли все %d посетителей", cfg.visitors);
            close_intake(why);
        }
    } else if (strcmp(msg, "HELLO DOOR") == 0) {
        if (door_client >= 0) {
            send_to(sock, from, "BYE вход уже работает");
            return;
        }
        int c = new_client(from, R_DOOR, 0);
        if (c < 0) return;
        door_client = c;
        char extra[100];        /* входу ещё: сколько всего посетителей, сколько уже пришло, интервалы, заказы */
        snprintf(extra, sizeof(extra), " %d %d %d %d %d %d", cfg.visitors, arrived, cfg.arrive_min, cfg.arrive_max,
                 cfg.max_dishes, cfg.vip_percent);
        welcome(c, extra);
        if (closed) send_cl(c, "CLOSE");
        event(WHO_DOOR, 0, arrived == 0 ? "открыт, впускает посетителей" : "подключён снова — посетители приходят дальше");
    } else if (strcmp(msg, "HELLO OBSERVER") == 0) {
        int c = new_client(from, R_OBSERVER, 0);
        if (c < 0) return;
        welcome(c, "");
        send_cl(c, "EV [%6.1f мин] Ресторан: сейчас пришло посетителей %d, ушло %d; в зале ждут %d; "
                   "очередь заказов кухни %d/%d, у раздачи %d; в зоне готовых блюд %d/%d; поваров %d, официантов %d",
                model_time(), arrived, finished, hall.len, kitchen.len, cfg.cap_orders, pass.len,
                zone_used, cfg.cap_ready, count_role(R_COOK), count_role(R_WAITER));
        event(WHO_REST, 0, "подключился наблюдатель (наблюдателей: %d)", count_role(R_OBSERVER));
    } else {
        send_to(sock, from, "BYE непонятное приветствие");
    }
}

/* Клиент ушёл: прислал LEAVE (Ctrl+C или kill) или долго молчит. Незаконченная работа
   возвращается, и ресторан работает дальше */
static void drop_client(int c, const char *how)
{
    int id = cl[c].id, role = cl[c].role;
    cl[c].used = 0;

    if (role == R_COOK) {
        cook_client[id] = -1;
        if (cook_busy[id]) {
            int o = cook_order[id], d = cook_dish[id];
            const Dish *dish = &orders[o].dish[d];
            Operation op = MENU[dish->menu].ops[dish->step];
            unit_cook[op.eq][cook_unit[id]] = -1;
            cook_busy[id] = 0;
            q_push_front(&ops, o * MAX_DISHES + d);
            event(WHO_COOK, id, "%s посреди операции «%s» (заказ #%d) — оборудование (%s №%d) освободилось, операция вернулась в очередь поваров",
                  how, op.name, o + 1, EQ_NAME[op.eq], cook_unit[id] + 1);
        } else {
            event(WHO_COOK, id, "%s — ушёл со смены", how);
        }
    } else if (role == R_WAITER) {
        waiter_client[id] = -1;
        if (waiter_state[id] == W_TAKING) {
            int v = waiter_order[id];
            if (vis_client[v] >= 0) {
                q_push_front(&hall, v);
                vis_state[v] = V_HALL;
                send_cl(vis_client[v], "WAITER_LEFT");
                event(WHO_WAITER, id, "%s, не приняв заказ — посетитель %d снова ждёт официанта", how, v + 1);
            } else {
                finish_visitor(v, F_LEFT);
            }
        } else if (waiter_state[id] == W_DELIVERING) {
            q_push_front(&ready, waiter_order[id]);
            event(WHO_WAITER, id, "%s по дороге — заказ #%d вернулся в зону готовых блюд", how, waiter_order[id] + 1);
        } else if (waiter_hold[id] >= 0) {
            event(WHO_WAITER, id, "%s — заказ #%d остался у раздачи, кухня примет его сама", how, waiter_hold[id] + 1);
        } else {
            event(WHO_WAITER, id, "%s — ушёл со смены", how);
        }
        waiter_state[id] = W_FREE;
        waiter_hold[id] = -1;
    } else if (role == R_VISITOR) {
        vis_client[id] = -1;
        if (vis_state[id] == V_HALL) {
            for (int i = 0; i < hall.len; i++)
                if (hall.item[i] == id) q_remove(&hall, i);
            event(WHO_VISITOR, id, "%s — ушёл, не дождавшись официанта", how);
            finish_visitor(id, F_LEFT);
        } else if (vis_state[id] != V_DONE) {
            event(WHO_VISITOR, id, "%s — ушёл, не дождавшись заказа (заказ всё равно доготовят)", how);
        }
    } else if (role == R_DOOR) {
        door_client = -1;
        event(WHO_DOOR, 0, closed ? "%s (вход уже закрыт)" : "%s — новые посетители не приходят, пока вход не запустят снова", how);
    } else if (role == R_OBSERVER) {
        event(WHO_REST, 0, "наблюдатель %s (наблюдателей: %d)", how, count_role(R_OBSERVER));
    }
}

static int find_client(const struct sockaddr_in *from)
{
    for (int c = 0; c < MAX_CLIENTS; c++)
        if (cl[c].used && cl[c].addr.sin_addr.s_addr == from->sin_addr.s_addr && cl[c].addr.sin_port == from->sin_port)
            return c;
    return -1;
}

/* Одна датаграмма */
static void handle(const struct sockaddr_in *from, const char *msg)
{
    int c = find_client(from);
    if (c < 0) {
        if (strncmp(msg, "HELLO", 5) == 0)
            hello(from, msg);
        else if (strncmp(msg, "ALIVE", 5) == 0)
            send_to(sock, from, "BYE сервер вас отключил: долго не было ответа");
        return;
    }
    cl[c].last_heard = now_ms();
    if (strncmp(msg, "HELLO", 5) == 0) {          /* WELCOME потерялся — повторяем */
        send_cl(c, "%s", cl[c].welcome);
        return;
    }
    if (strcmp(msg, "LEAVE") == 0) {
        if (!(cl[c].role == R_VISITOR && vis_state[cl[c].id] == V_DONE))
            drop_client(c, cl[c].role == R_OBSERVER ? "отключился" : "отключился сам");
        else
            cl[c].used = 0;
        return;
    }

    /* подтверждение задания: DONE/TAKEN/DELIVERED номер или ALIVE номер */
    int n = -1;
    char word[16];
    if (sscanf(msg, "%15s %d", word, &n) == 2 && n >= 0 && n == cl[c].task) {
        cl[c].task = -1;
        if (cl[c].role == R_COOK)
            cook_done(cl[c].id);
        else if (cl[c].role == R_WAITER && waiter_state[cl[c].id] == W_TAKING)
            waiter_took(cl[c].id);
        else if (cl[c].role == R_WAITER)
            waiter_gave(cl[c].id);
    }

    /* ответ на ALIVE: то, что клиент мог не получить, иначе просто OK */
    if (strncmp(msg, "ALIVE", 5) == 0) {
        if (cl[c].task >= 0)
            send_cl(c, "%s", cl[c].task_msg);
        else if (cl[c].final_msg[0] != '\0')
            send_cl(c, "%s", cl[c].final_msg);
        else if (cl[c].role == R_DOOR && closed)
            send_cl(c, "CLOSE");
        else
            send_cl(c, "OK");
    }
}

static void check_timeouts(void)
{
    double now = now_ms();
    for (int c = 0; c < MAX_CLIENTS; c++) {
        if (!cl[c].used || now - cl[c].last_heard <= CLIENT_TIMEOUT_MS) continue;
        if (cl[c].role == R_VISITOR && vis_state[cl[c].id] == V_DONE)
            cl[c].used = 0;             /* ушедший посетитель просто перестал писать */
        else
            drop_client(c, "не отвечает");
    }
}


static void print_summary(void)
{
    text("\n=== Итоги ===");
    text("Модельное время: %.1f мин", model_time());
    text("Пришло посетителей: %d", arrived);
    if (served > 0)
        text("Обслужено: %d (в среднем %.1f мин в ресторане)", served, total_time / served);
    else
        text("Обслужено: 0");
    text("Отменено невыполнимых заказов: %d", cancelled);
    text("Ушли сами (отключились): %d", left_early);
    text("Не обслужено к моменту остановки: %d", arrived - finished);
    text("Приготовлено блюд: %d, выполнено операций: %d", dishes_done, ops_done);
    for (int w = 0; w < MAX_STAFF; w++)
        if (waiter_seen[w])
            text("  Официант %d: принял заказов — %d, выдал — %d", w + 1, waiter_taken[w], waiter_delivered[w]);
    for (int c = 0; c < MAX_STAFF; c++)
        if (cook_seen[c])
            text("  Повар %d: операций — %d, готовил %d мин", c + 1, cook_ops[c], cook_minutes[c]);
    text("Нарушений инвариантов: %d", violations);
}

int main(int argc, char **argv)
{
    if (argc != 2 || parse_port(argv[1]) < 0) {
        write_str(STDERR_FILENO, "Запуск: ./server ПОРТ   (например ./server 5000)\n");
        return 1;
    }
    int port = parse_port(argv[1]);
    sock = udp_server(port);
    if (sock < 0) {
        write_str(STDERR_FILENO, "Ошибка: не удалось открыть порт (может быть, он уже занят)\n");
        return 1;
    }
    for (int i = 0; i < MAX_STAFF; i++) cook_client[i] = waiter_client[i] = waiter_hold[i] = -1;
    for (int t = 0; t < EQ_TYPES; t++)
        for (int u = 0; u < MAX_UNITS; u++) unit_cook[t][u] = -1;

    read_config();
    open_log("restaurant_server.log");
    print_config();

    struct sigaction sa;
    sa.sa_handler = on_sigint;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;            /* без SA_RESTART: Ctrl+C прерывает poll */
    sigaction(SIGINT, &sa, NULL);

    log_text("Сервер ждёт датаграммы на UDP-порту %d. Клиенты запускаются так (IP — адрес этого компьютера):", port);
    log_text("  ./cook IP %d   ./waiter IP %d   ./door IP %d   ./observer IP %d", port, port, port, port);
    log_text("Ctrl+C здесь: если вход открыт — закрыть его и дообслужить тех, кто внутри; если закрыт — остановить сразу\n");
    start_clock(0);
    event(WHO_REST, 0, "ресторан открыт, ждём сотрудников и посетителей");

    int used = 0;
    char msg[MSG_LEN];
    struct sockaddr_in from;
    while (1) {
        while (ctrl_c > used) {
            used++;
            if (!closed) {
                close_intake("получен Ctrl+C — вход закрыт, дообслуживаем тех, кто внутри");
            } else {
                stop_now = 1;
                event(WHO_REST, 0, "получен Ctrl+C — немедленная остановка");
            }
        }
        if (stop_now || (closed && finished == arrived)) break;

        /* ждём датаграммы не дольше 200 мс, чтобы вовремя замечать молчащих клиентов */
        struct pollfd p = { sock, POLLIN, 0 };
        if (poll(&p, 1, 200) < 0 && errno != EINTR) break;
        while (recv_from(sock, msg, sizeof(msg), &from) >= 0)
            handle(&from, msg);
        check_timeouts();
        while (coordinator_step()) {
        }
        give_cooks_work();
        give_waiters_work();
    }

    event(WHO_REST, 0, stop_now ? "моделирование остановлено" : "все посетители ушли — ресторан закрывается");
    print_summary();
    log_text("Журнал сервера сохранён в файл restaurant_server.log");

    /* BYE всем клиентам — три раза, вдруг датаграмма потеряется. Если потеряются все три,
       клиент сам заметит, что сервер молчит */
    for (int k = 0; k < 3; k++)
        for (int c = 0; c < MAX_CLIENTS; c++)
            if (cl[c].used)
                send_cl(c, stop_now ? "BYE ресторан закрыт немедленно" : "BYE ресторан закрылся");
    close(sock);
    close_log();
    return 0;
}
