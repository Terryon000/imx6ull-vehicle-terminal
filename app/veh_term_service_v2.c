#define _POSIX_C_SOURCE 200809L

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define DEFAULT_PORT 9000
#define DHT11_DATA_SIZE 5
#define Q_SIZE 32
#define MSG_LEN 256

/* ---------------- 全局状态 ---------------- */
static volatile sig_atomic_t running = 1;
static int wdt_fd = -1;
static int dht11_fd = -1;
static int input_fd = -1;
static int server_fd = -1;

/* 客户端连接:由网络线程独占管理(接管/发送/关闭),无竞态无需锁 */
static int client_fd = -1;

/* ---------------- 消息队列(线程安全,生产者-消费者) ---------------- */
struct msg_queue {
    char buf[Q_SIZE][MSG_LEN];
    int head, tail, count;
    int stopped;
    pthread_mutex_t lock;
    pthread_cond_t not_empty, not_full;
};
static struct msg_queue mq;

static void mq_init(struct msg_queue *q)
{
    q->head = q->tail = q->count = 0;
    q->stopped = 0;
    pthread_mutex_init(&q->lock, NULL);
    pthread_cond_init(&q->not_empty, NULL);
    pthread_cond_init(&q->not_full, NULL);
}

static int mq_put(struct msg_queue *q, const char *msg)
{
    pthread_mutex_lock(&q->lock);
    while (q->count == Q_SIZE && !q->stopped)
        pthread_cond_wait(&q->not_full, &q->lock);
    if (q->stopped) {
        pthread_mutex_unlock(&q->lock);
        return -1;
    }
    strncpy(q->buf[q->tail], msg, MSG_LEN - 1);
    q->buf[q->tail][MSG_LEN - 1] = '\0';
    q->tail = (q->tail + 1) % Q_SIZE;
    q->count++;
    pthread_cond_signal(&q->not_empty);
    pthread_mutex_unlock(&q->lock);
    return 0;
}

static void mq_stop(struct msg_queue *q)
{
    pthread_mutex_lock(&q->lock);
    q->stopped = 1;
    pthread_cond_broadcast(&q->not_empty);
    pthread_cond_broadcast(&q->not_full);
    pthread_mutex_unlock(&q->lock);
}

/* 带超时的取:网络线程要兼顾"收连接"和"发数据"两个输入,不能无限阻塞 */
static int mq_get_timeout(struct msg_queue *q, char *out, int timeout_ms)
{
    struct timespec ts;
    int ret = 0;

    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += timeout_ms / 1000;
    ts.tv_nsec += (timeout_ms % 1000) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec++;
        ts.tv_nsec -= 1000000000L;
    }

    pthread_mutex_lock(&q->lock);
    while (q->count == 0 && !q->stopped) {
        ret = pthread_cond_timedwait(&q->not_empty, &q->lock, &ts);
        if (ret == ETIMEDOUT)
            break;              /* 超时:没货就返回,让调用者处理别的事 */
    }
    if (q->stopped && q->count == 0) {
        pthread_mutex_unlock(&q->lock);
        return -1;
    }
    if (q->count == 0) {        /* 超时且无货 */
        pthread_mutex_unlock(&q->lock);
        return -2;
    }
    strncpy(out, q->buf[q->head], MSG_LEN - 1);
    out[MSG_LEN - 1] = '\0';
    q->head = (q->head + 1) % Q_SIZE;
    q->count--;
    pthread_cond_signal(&q->not_full);
    pthread_mutex_unlock(&q->lock);
    return 0;
}

/* ---------------- 连接队列(新连接 fd 的投递通道,修复 fd 复用竞态) ---------------- */
struct fd_queue {
    int buf[Q_SIZE];
    int head, tail, count;
    pthread_mutex_t lock;
    pthread_cond_t not_empty;
};
static struct fd_queue fq;

static void fq_init(struct fd_queue *q)
{
    q->head = q->tail = q->count = 0;
    pthread_mutex_init(&q->lock, NULL);
    pthread_cond_init(&q->not_empty, NULL);
}

static void fq_put(struct fd_queue *q, int fd)
{
    pthread_mutex_lock(&q->lock);
    if (q->count < Q_SIZE) {            /* 连接队列满了就丢新连接(单客户端语义) */
        q->buf[q->tail] = fd;
        q->tail = (q->tail + 1) % Q_SIZE;
        q->count++;
        pthread_cond_signal(&q->not_empty);
    } else {
        close(fd);                      /* 队列满:直接拒绝 */
    }
    pthread_mutex_unlock(&q->lock);
}

static int fq_tryget(struct fd_queue *q, int *fd)
{
    int ret = -1;
    pthread_mutex_lock(&q->lock);
    if (q->count > 0) {
        *fd = q->buf[q->head];
        q->head = (q->head + 1) % Q_SIZE;
        q->count--;
        ret = 0;
    }
    pthread_mutex_unlock(&q->lock);
    return ret;
}

/* ---------------- 工具函数(v1 保留) ---------------- */
static void handle_signal(int sig)
{
    (void)sig;
    running = 0;
}

static int send_line(int *fd, const char *line)
{
    size_t remaining = strlen(line);
    const char *cursor = line;

    if (*fd < 0)
        return 0;

    while (remaining > 0) {
        ssize_t sent = send(*fd, cursor, remaining, MSG_NOSIGNAL);
        if (sent < 0 && errno == EINTR)
            continue;
        if (sent <= 0) {
            fprintf(stderr, "Client disconnected: %s\n",
                    sent == 0 ? "connection closed" : strerror(errno));
            close(*fd);
            *fd = -1;
            return -1;
        }
        cursor += sent;
        remaining -= (size_t)sent;
    }
    return 0;
}

static int read_dht11(int fd, unsigned char data[DHT11_DATA_SIZE])
{
    ssize_t count;

    do {
        count = read(fd, data, DHT11_DATA_SIZE);
    } while (count < 0 && errno == EINTR);

    if (count != DHT11_DATA_SIZE)
        return -1;

    if ((unsigned char)(data[0] + data[1] + data[2] + data[3]) != data[4]) {
        errno = EIO;
        return -1;
    }
    return 0;
}

/* ---------------- 线程 1:采集(DHT11 每秒采样) ---------------- */
static void *collect_thread(void *arg)
{
    (void)arg;
    struct timespec next;

    clock_gettime(CLOCK_MONOTONIC, &next);
    while (running) {
        unsigned char data[DHT11_DATA_SIZE];
        char line[MSG_LEN];

        if (read_dht11(dht11_fd, data) == 0) {
            snprintf(line, sizeof(line),
                     "{\"type\":\"sensor\",\"humidity\":%u.%u,\"temperature\":%u.%u}\n",
                     (unsigned int)data[0], (unsigned int)data[1],
                     (unsigned int)data[2], (unsigned int)data[3]);
        } else {
            snprintf(line, sizeof(line),
                     "{\"type\":\"sensor\",\"error\":\"read_failed\"}\n");
        }
        mq_put(&mq, line);

        /* 睡到下一个整秒(绝对时间,不受处理耗时影响) */
        next.tv_sec += 1;
        clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, NULL);
    }
    return NULL;
}

/* ---------------- 线程 2:事件(按键阻塞读) ---------------- */
static void *event_thread(void *arg)
{
    (void)arg;
    struct input_event ev;

    while (running) {
        ssize_t count = read(input_fd, &ev, sizeof(ev));
        if (count != (ssize_t)sizeof(ev)) {
            /* 出错或 fd 被主线程关闭(退出信号),结束线程 */
            if (running || (count < 0 && errno != EINTR))
                fprintf(stderr, "input read ended: %s\n",
                        count == 0 ? "EOF" : strerror(errno));
            break;
        }
        if (ev.type == EV_KEY) {
            char line[MSG_LEN];
            snprintf(line, sizeof(line),
                     "{\"type\":\"key\",\"code\":%u,\"value\":%d}\n",
                     (unsigned int)ev.code, ev.value);
            mq_put(&mq, line);
        }
    }
    return NULL;
}

/* ---------------- 线程 3:网络(收连接 + 取队列发客户端) ---------------- */
static void *net_thread(void *arg)
{
    (void)arg;
    char line[MSG_LEN];
    int new_fd;

    while (running) {
        /* 1. 收新连接:接管与关闭旧连接全在本线程,杜绝 fd 复用竞态 */
        while (fq_tryget(&fq, &new_fd) == 0) {
            int old = client_fd;        /* 本线程独占写,无需锁 */
            client_fd = new_fd;
            if (old >= 0)
                close(old);             /* 单客户端:新挤旧,由本线程关闭 */
            printf("Client connected\n");
        }

        /* 2. 发数据:带超时取,没货就回到第 1 步收连接 */
        {
            int ret = mq_get_timeout(&mq, line, 100);
            if (ret == -1)      /* stopped:退出 */
                break;
            if (ret == -2)      /* 超时无货:回去收连接,继续循环 */
                continue;
        }

        if (client_fd >= 0 && send_line(&client_fd, line) < 0) {
            /* send_line 内部已 close 并置 -1,无需额外处理 */
            printf("Client disconnected\n");
        }
        /* 无客户端时数据直接丢弃(单客户端语义) */
    }
    return NULL;
}

/* ---------------- 主线程 ---------------- */
int main(int argc, char **argv)
{
    const char *dht11_path = "/dev/mydht11";   /* 项目自写驱动节点,避开内核自带 100ask_dht11 */
    const char *input_path = NULL;
    int port = DEFAULT_PORT;
    int option;
    pthread_t t_collect, t_event, t_net;
    struct sockaddr_in address;
    int reuse_address = 1;

    while ((option = getopt(argc, argv, "p:d:i:h")) != -1) {
        switch (option) {
        case 'p':
            port = atoi(optarg);
            break;
        case 'd':
            dht11_path = optarg;
            break;
        case 'i':
            input_path = optarg;
            break;
        default:
            fprintf(stderr, "Usage: %s [-p port] [-d dht11_device] [-i input_event_device]\n",
                    argv[0]);
            return EXIT_FAILURE;
        }
    }

    /* 外设初始化(v1 保留) */
    dht11_fd = open(dht11_path, O_RDONLY);
    if (dht11_fd < 0) {
        fprintf(stderr, "Cannot open %s: %s\n", dht11_path, strerror(errno));
        return EXIT_FAILURE;
    }

    if (input_path) {
        input_fd = open(input_path, O_RDONLY);   /* 阻塞读:事件线程专用 */
        if (input_fd < 0)
            fprintf(stderr, "Cannot open %s; continuing without key events: %s\n",
                    input_path, strerror(errno));
    }

    server_fd = socket(AF_INET, SOCK_STREAM, 0);
    setsockopt(server_fd, SOL_SOCKET, SO_REUSEADDR, &reuse_address, sizeof(reuse_address));
    memset(&address, 0, sizeof(address));
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_ANY);
    address.sin_port = htons((unsigned short)port);
    if (bind(server_fd, (struct sockaddr *)&address, sizeof(address)) < 0) {
        perror("bind");
        return EXIT_FAILURE;
    }
    if (listen(server_fd, 1) < 0) {
        perror("listen");
        return EXIT_FAILURE;
    }

    /* listen fd 改非阻塞:主线程 accept 不能被卡住(还要喂狗) */
    {
        int flags = fcntl(server_fd, F_GETFL, 0);
        fcntl(server_fd, F_SETFL, flags | O_NONBLOCK);
    }

    signal(SIGINT, handle_signal);
    signal(SIGTERM, handle_signal);
    signal(SIGPIPE, SIG_IGN);

    wdt_fd = open("/dev/watchdog", O_WRONLY);
    if (wdt_fd < 0)
        fprintf(stderr, "Cannot open /dev/watchdog: %s; continuing without it\n",
                strerror(errno));

    mq_init(&mq);
    fq_init(&fq);

    pthread_create(&t_collect, NULL, collect_thread, NULL);
    if (input_fd >= 0)
        pthread_create(&t_event, NULL, event_thread, NULL);
    pthread_create(&t_net, NULL, net_thread, NULL);

    printf("v2 listening on TCP port %d (multithreaded)\n", port);

    /* 主循环:非阻塞 accept + 喂狗(主循环活着=系统健康)
     * accept 到的新 fd 只投递进连接队列,不碰 client_fd、不 close——
     * 连接的接管与关闭全归网络线程,消除 fd 复用竞态 */
    while (running) {
        int fd = accept(server_fd, NULL, NULL);
        if (fd >= 0) {
            fq_put(&fq, fd);
        } else if (errno != EAGAIN && errno != EWOULDBLOCK) {
            perror("accept");
            break;
        }

        if (wdt_fd >= 0)
            write(wdt_fd, "1", 1);      /* 喂狗 */

        nanosleep(&(struct timespec){0, 100 * 1000 * 1000}, NULL);  /* 100ms 节奏 */
    }

    /* 收尾:唤醒所有阻塞中的线程 */
    mq_stop(&mq);
    if (input_fd >= 0)
        close(input_fd);                /* 唤醒事件线程的阻塞 read */

    pthread_join(t_collect, NULL);
    if (input_fd >= 0)
        pthread_join(t_event, NULL);
    pthread_join(t_net, NULL);

    if (wdt_fd >= 0) {
        write(wdt_fd, "V", 1);          /* magic close:停狗 */
        close(wdt_fd);
    }
    if (client_fd >= 0)
        close(client_fd);
    close(server_fd);
    close(dht11_fd);

    printf("v2 exit clean\n");
    return EXIT_SUCCESS;
}
