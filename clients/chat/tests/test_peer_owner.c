/*
 * Chat refuses a daemon socket under /tmp that another user owns (anyone can
 * create a name there). The chat source is compiled in with LORACHAT_NO_MAIN
 * and a foreign expected uid, so every listener of this test counts as
 * "another user":
 *   - under /tmp: the data connect, the CONF check at start, send_lora_config
 *     and config_query are all refused, and no byte reaches the listener;
 *   - outside /tmp (here /dev/shm, like /run/loraham where the daemon runs as
 *     its own user): the connect is not checked and succeeds;
 *   - a /tmp symlink to that socket outside /tmp is refused.
 * Own-uid connects under /tmp are covered by test_socket_options.c.
 */
#define LORACHAT_EUID() (geteuid() + 1)
#define LORACHAT_NO_MAIN
#include "../lorachat_ncurses_113.c"

#include <poll.h>
#include <signal.h>
#include <sys/wait.h>

static int g_ok = 0, g_fail = 0;

static void expect(const char *name, int cond)
{
    if (cond) {
        g_ok++;
        printf("[ OK ] %s\n", name);
    } else {
        g_fail++;
        printf("[FAIL] %s\n", name);
    }
}

static int listen_at(const char *path)
{
    struct sockaddr_un a;
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    memset(&a, 0, sizeof(a));
    a.sun_family = AF_UNIX;
    strncpy(a.sun_path, path, sizeof(a.sun_path) - 1);
    unlink(path);
    if (bind(fd, (struct sockaddr *)&a, sizeof(a)) != 0 || listen(fd, 4) != 0)
        return -1;
    return fd;
}

/* The check runs after connect, so the listener always gets a connection:
 * it must arrive (2 s) and close without a byte. */
static int nothing_received(int lfd)
{
    struct pollfd p = { lfd, POLLIN, 0 };
    char buf[64];
    if (poll(&p, 1, 2000) <= 0)
        return 0;
    int c = accept(lfd, NULL, NULL);
    if (c < 0)
        return 0;
    struct pollfd q = { c, POLLIN, 0 };
    ssize_t r = poll(&q, 1, 2000) > 0 ? recv(c, buf, sizeof(buf), 0) : 1;
    close(c);
    return r == 0;
}

static void parse_paths(const char *data, const char *conf)
{
    char *argv[] = { "chat", "--data-socket", (char *)data, "--conf-socket", (char *)conf, NULL };
    g_data_socket_opt = NULL;
    g_conf_socket_opt = NULL;
    lorachat_parse_args(5, argv);
}

int main(void)
{
    char tmpl[] = "/tmp/loraham-chat-owner.XXXXXX";
    char shm[] = "/dev/shm/loraham-chat-owner.XXXXXX";
    char data[160], conf[160], cmd[200];
    if (!mkdtemp(tmpl) || !mkdtemp(shm))
        return 1;

    snprintf(data, sizeof(data), "%s/lora-t1.sock", tmpl);
    snprintf(conf, sizeof(conf), "%s/loraconf-t1.sock", tmpl);
    int ld = listen_at(data), lc = listen_at(conf);
    expect("test listeners up under /tmp", ld >= 0 && lc >= 0);
    parse_paths(data, conf);

    errno = 0;
    expect("/tmp, another user: the data connect is refused (EACCES)",
           lorachat_connect_data() != 0 && errno == EACCES);
    expect("/tmp, another user: no byte on the data socket", nothing_received(ld));
    expect("/tmp, another user: the CONF check at start is refused", lorachat_check_conf() != 0);
    expect("/tmp, another user: no byte on the CONF socket after the check", nothing_received(lc));
    send_lora_config("868.1");
    expect("/tmp, another user: send_lora_config sends nothing", nothing_received(lc));

    /* config_query reads with no timeout of its own: a child, ended by alarm
     * or by the kill below, so a connected run cannot hang the test. A failed
     * fork (-1) is never signalled: kill(-1) reaches every process of the user. */
    pid_t qp = fork();
    if (qp == 0) {
        char q[64];
        alarm(5);
        _exit(config_query("GET STATUS\n", q, sizeof(q)) == -1 ? 0 : 1);
    }
    expect("/tmp, another user: config_query sends nothing", qp > 0 && nothing_received(lc));
    if (qp > 0) {
        kill(qp, SIGKILL);
        waitpid(qp, NULL, 0);
    }
    close(ld);
    close(lc);

    /* Outside /tmp the peer is not checked. */
    snprintf(data, sizeof(data), "%s/lora-t1.sock", shm);
    snprintf(conf, sizeof(conf), "%s/loraconf-t1.sock", shm);
    ld = listen_at(data);
    lc = listen_at(conf);
    expect("test listeners up under /dev/shm", ld >= 0 && lc >= 0);
    parse_paths(data, conf);
    expect("outside /tmp, another user: the data connect succeeds", lorachat_connect_data() == 0);
    close(sock_fd);

    /* A /tmp name that links to the socket outside /tmp is still /tmp. */
    char link[160];
    snprintf(link, sizeof(link), "%s/lora-link.sock", tmpl);
    expect("symlink under /tmp up", symlink(data, link) == 0);
    parse_paths(link, conf);
    errno = 0;
    expect("/tmp symlink to a socket outside /tmp, another user: refused (EACCES)",
           lorachat_connect_data() != 0 && errno == EACCES);
    close(ld);
    close(lc);

    snprintf(cmd, sizeof(cmd), "rm -rf '%s' '%s'", tmpl, shm);
    if (system(cmd) != 0)
        printf("note: could not remove %s %s\n", tmpl, shm);
    printf("\nSummary: ok=%d fail=%d\n", g_ok, g_fail);
    return g_fail ? 1 : 0;
}
