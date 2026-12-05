#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#define DEFAULT_CTRL_PORT 21021
#define CMD_BUF_SIZE 1024
#define XFER_BUF_SIZE 8192

typedef struct {
    int ctrl_fd;
    int logged_in;
    int has_port;
    struct sockaddr_in data_addr;
    char root_dir[PATH_MAX];
} client_session_t;

static int send_all(int fd, const void *buf, size_t len) {
    const unsigned char *p = (const unsigned char *)buf;
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = send(fd, p + sent, len - sent, 0);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            return -1;
        }
        sent += (size_t)n;
    }
    return 0;
}

static int send_list_line_bytes(int data_fd, const char *src, size_t len) {
    char out[XFER_BUF_SIZE * 2];
    size_t out_len = 0;

    for (size_t i = 0; i < len; i++) {
        char c = src[i];
        if (c == '\n') {
            if (out_len == 0 || out[out_len - 1] != '\r') {
                out[out_len++] = '\r';
            }
            out[out_len++] = '\n';
        } else {
            out[out_len++] = c;
        }

        if (out_len >= sizeof(out) - 2) {
            if (send_all(data_fd, out, out_len) < 0) {
                return -1;
            }
            out_len = 0;
        }
    }

    if (out_len > 0 && send_all(data_fd, out, out_len) < 0) {
        return -1;
    }
    return 0;
}

static int send_reply(int ctrl_fd, const char *msg) {
    return send_all(ctrl_fd, msg, strlen(msg));
}

static int write_all(int fd, const void *buf, size_t len) {
    const unsigned char *p = (const unsigned char *)buf;
    size_t written = 0;
    while (written < len) {
        ssize_t n = write(fd, p + written, len - written);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            return -1;
        }
        written += (size_t)n;
    }
    return 0;
}

static void trim_crlf(char *line) {
    size_t len = strlen(line);
    while (len > 0 && (line[len - 1] == '\r' || line[len - 1] == '\n')) {
        line[--len] = '\0';
    }
}

static int parse_port_arg(const char *str, int *out_port) {
    if (!str || *str == '\0') {
        return -1;
    }

    errno = 0;
    char *endptr = NULL;
    long val = strtol(str, &endptr, 10);
    if (errno != 0 || endptr == str || *endptr != '\0') {
        return -1;
    }
    if (val <= 0 || val > 65535L) {
        return -1;
    }

    *out_port = (int)val;
    return 0;
}

static int parse_u8_field(const char **cursor, int expect_comma, unsigned int *out) {
    const char *p = *cursor;
    if (!p || *p == '\0' || !isdigit((unsigned char)*p)) {
        return -1;
    }

    errno = 0;
    char *endptr = NULL;
    unsigned long val = strtoul(p, &endptr, 10);
    if (errno != 0 || endptr == p || val > 255ul) {
        return -1;
    }

    if (expect_comma) {
        if (*endptr != ',') {
            return -1;
        }
        *cursor = endptr + 1;
    } else {
        if (*endptr != '\0') {
            return -1;
        }
        *cursor = endptr;
    }

    *out = (unsigned int)val;
    return 0;
}

/* Maps "", ".", "/", or "/subdir/file" onto sess->root_dir safely. */
static int resolve_ftp_path(const client_session_t *sess, const char *rel_arg,
                            char *out_path, size_t out_size) {
    char clean_rel[PATH_MAX];
    const char *p = rel_arg ? rel_arg : "";

    while (*p == ' ') p++;
    while (*p == '/') p++;

    size_t rlen = strlen(p);
    while (rlen > 0 && p[rlen - 1] == '/') {
        rlen--;
    }

    if (rlen == 0) {
        int written = snprintf(out_path, out_size, "%s", sess->root_dir);
        return (written > 0 && (size_t)written < out_size) ? 0 : -1;
    }

    if (rlen >= sizeof(clean_rel)) {
        return -1;
    }
    memcpy(clean_rel, p, rlen);
    clean_rel[rlen] = '\0';

    /* Reject ".." path components to keep access within home root_dir */
    char tmp[PATH_MAX];
    snprintf(tmp, sizeof(tmp), "%s", clean_rel);
    char *saveptr = NULL;
    for (char *tok = strtok_r(tmp, "/", &saveptr); tok != NULL;
         tok = strtok_r(NULL, "/", &saveptr)) {
        if (strcmp(tok, "..") == 0) {
            return -1;
        }
    }

    int written = snprintf(out_path, out_size, "%s/%s", sess->root_dir, clean_rel);
    return (written > 0 && (size_t)written < out_size) ? 0 : -1;
}

static int open_data_connection(client_session_t *sess) {
    if (!sess->has_port) {
        send_reply(sess->ctrl_fd, "425 Use PORT first.\r\n");
        return -1;
    }

    int data_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (data_fd < 0) {
        send_reply(sess->ctrl_fd, "425 Can't open data connection.\r\n");
        return -1;
    }

    if (connect(data_fd, (struct sockaddr *)&sess->data_addr, sizeof(sess->data_addr)) < 0) {
        close(data_fd);
        send_reply(sess->ctrl_fd, "425 Can't open data connection.\r\n");
        return -1;
    }

    sess->has_port = 0;
    return data_fd;
}

static int handle_port_cmd(client_session_t *sess, const char *arg) {
    if (!arg) {
        return send_reply(sess->ctrl_fd, "501 Syntax error in parameters or arguments.\r\n");
    }

    const char *cursor = arg;
    unsigned int a1 = 0, a2 = 0, a3 = 0, a4 = 0, p1 = 0, p2 = 0;
    if (parse_u8_field(&cursor, 1, &a1) < 0 ||
        parse_u8_field(&cursor, 1, &a2) < 0 ||
        parse_u8_field(&cursor, 1, &a3) < 0 ||
        parse_u8_field(&cursor, 1, &a4) < 0 ||
        parse_u8_field(&cursor, 1, &p1) < 0 ||
        parse_u8_field(&cursor, 0, &p2) < 0) {
        return send_reply(sess->ctrl_fd, "501 Syntax error in parameters or arguments.\r\n");
    }

    uint16_t port = (uint16_t)(p1 * 256u + p2);
    memset(&sess->data_addr, 0, sizeof(sess->data_addr));
    sess->data_addr.sin_family = AF_INET;
    sess->data_addr.sin_port = htons(port);
    if (inet_pton(AF_INET, "127.0.0.1", &sess->data_addr.sin_addr) <= 0) {
        return send_reply(sess->ctrl_fd, "425 Can't set data address.\r\n");
    }
    sess->has_port = 1;
    return send_reply(sess->ctrl_fd, "200 PORT command successful.\r\n");
}

static int handle_stor_cmd(client_session_t *sess, const char *arg) {
    if (!arg || *arg == '\0') {
        return send_reply(sess->ctrl_fd, "501 Missing filename.\r\n");
    }

    char target_path[PATH_MAX];
    if (resolve_ftp_path(sess, arg, target_path, sizeof(target_path)) < 0) {
        return send_reply(sess->ctrl_fd, "550 Invalid path.\r\n");
    }

    int data_fd = open_data_connection(sess);
    if (data_fd < 0) {
        return 0;
    }

    int file_fd = open(target_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (file_fd < 0) {
        close(data_fd);
        return send_reply(sess->ctrl_fd, "550 Failed to open destination file.\r\n");
    }

    send_reply(sess->ctrl_fd, "150 Opening binary mode data connection.\r\n");

    unsigned char buf[XFER_BUF_SIZE];
    int io_err = 0;
    while (1) {
        ssize_t n = recv(data_fd, buf, sizeof(buf), 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            io_err = 1;
            break;
        }
        if (n == 0) {
            break;
        }
        if (write_all(file_fd, buf, (size_t)n) < 0) {
            io_err = 1;
            break;
        }
    }

    close(file_fd);
    close(data_fd);

    if (io_err) {
        return send_reply(sess->ctrl_fd, "426 Connection closed; transfer aborted.\r\n");
    }
    return send_reply(sess->ctrl_fd, "226 Transfer complete.\r\n");
}

static int handle_retr_cmd(client_session_t *sess, const char *arg) {
    if (!arg || *arg == '\0') {
        return send_reply(sess->ctrl_fd, "501 Missing filename.\r\n");
    }

    char target_path[PATH_MAX];
    if (resolve_ftp_path(sess, arg, target_path, sizeof(target_path)) < 0) {
        return send_reply(sess->ctrl_fd, "550 File not found.\r\n");
    }

    struct stat st;
    if (stat(target_path, &st) < 0 || !S_ISREG(st.st_mode)) {
        return send_reply(sess->ctrl_fd, "550 Failed to open file.\r\n");
    }

    int file_fd = open(target_path, O_RDONLY);
    if (file_fd < 0) {
        return send_reply(sess->ctrl_fd, "550 Failed to open file.\r\n");
    }

    int data_fd = open_data_connection(sess);
    if (data_fd < 0) {
        close(file_fd);
        return 0;
    }

    send_reply(sess->ctrl_fd, "150 Opening binary mode data connection.\r\n");

    unsigned char buf[XFER_BUF_SIZE];
    int io_err = 0;
    while (1) {
        ssize_t n = read(file_fd, buf, sizeof(buf));
        if (n < 0) {
            if (errno == EINTR) continue;
            io_err = 1;
            break;
        }
        if (n == 0) {
            break;
        }
        if (send_all(data_fd, buf, (size_t)n) < 0) {
            io_err = 1;
            break;
        }
    }

    close(file_fd);
    close(data_fd);

    if (io_err) {
        return send_reply(sess->ctrl_fd, "426 Connection closed; transfer aborted.\r\n");
    }
    return send_reply(sess->ctrl_fd, "226 Transfer complete.\r\n");
}

static int handle_list_cmd(client_session_t *sess, const char *arg) {
    char target_path[PATH_MAX];
    if (resolve_ftp_path(sess, arg, target_path, sizeof(target_path)) < 0) {
        return send_reply(sess->ctrl_fd, "550 Invalid directory.\r\n");
    }

    if (access(target_path, F_OK) < 0) {
        return send_reply(sess->ctrl_fd, "550 No such file or directory.\r\n");
    }

    int data_fd = open_data_connection(sess);
    if (data_fd < 0) {
        return 0;
    }

    int pipefd[2];
    if (pipe(pipefd) < 0) {
        close(data_fd);
        return send_reply(sess->ctrl_fd, "451 Local error in processing.\r\n");
    }

    pid_t pid = fork();
    if (pid < 0) {
        close(pipefd[0]);
        close(pipefd[1]);
        close(data_fd);
        return send_reply(sess->ctrl_fd, "451 Local error in processing.\r\n");
    }

    if (pid == 0) {
        close(pipefd[0]);
        dup2(pipefd[1], STDOUT_FILENO);
        dup2(pipefd[1], STDERR_FILENO);
        close(pipefd[1]);
        execlp("ls", "ls", "-l", target_path, (char *)NULL);
        _exit(127);
    }

    close(pipefd[1]);
    send_reply(sess->ctrl_fd, "150 Here comes the directory listing.\r\n");

    char lbuf[XFER_BUF_SIZE];
    int io_err = 0;
    while (1) {
        ssize_t n = read(pipefd[0], lbuf, sizeof(lbuf));
        if (n < 0) {
            if (errno == EINTR) continue;
            io_err = 1;
            break;
        }
        if (n == 0) break;
        if (send_list_line_bytes(data_fd, lbuf, (size_t)n) < 0) {
            io_err = 1;
            break;
        }
    }

    close(pipefd[0]);
    close(data_fd);

    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) break;
    }

    if (io_err) {
        return send_reply(sess->ctrl_fd, "426 Connection closed; transfer aborted.\r\n");
    }
    return send_reply(sess->ctrl_fd, "226 Directory send OK.\r\n");
}

static int handle_mkd_cmd(const client_session_t *sess, const char *arg) {
    if (!arg || *arg == '\0') {
        return send_reply(sess->ctrl_fd, "501 Missing directory name.\r\n");
    }

    char target_path[PATH_MAX];
    if (resolve_ftp_path(sess, arg, target_path, sizeof(target_path)) < 0) {
        return send_reply(sess->ctrl_fd, "550 Invalid directory name.\r\n");
    }

    if (mkdir(target_path, 0755) < 0) {
        if (errno == EEXIST) {
            return send_reply(sess->ctrl_fd, "550 Directory already exists.\r\n");
        }
        return send_reply(sess->ctrl_fd, "550 Create directory operation failed.\r\n");
    }

    char reply[PATH_MAX + 32];
    snprintf(reply, sizeof(reply), "257 \"%s\" created.\r\n", arg);
    return send_reply(sess->ctrl_fd, reply);
}

static void *client_thread(void *arg) {
    client_session_t *sess = (client_session_t *)arg;
    char buf[CMD_BUF_SIZE];
    size_t buf_len = 0;

    send_reply(sess->ctrl_fd, "220 Simple FTP Server ready.\r\n");

    while (1) {
        ssize_t n = recv(sess->ctrl_fd, buf + buf_len, sizeof(buf) - 1 - buf_len, 0);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            break;
        }
        buf_len += (size_t)n;
        buf[buf_len] = '\0';

        char *newline;
        while ((newline = strchr(buf, '\n')) != NULL) {
            *newline = '\0';
            trim_crlf(buf);

            if (buf[0] != '\0') {
                char *space = strchr(buf, ' ');
                const char *cmd_arg = NULL;
                if (space) {
                    *space = '\0';
                    cmd_arg = space + 1;
                    while (*cmd_arg == ' ') cmd_arg++;
                }

                for (char *p = buf; *p; p++) {
                    *p = (char)toupper((unsigned char)*p);
                }

                if (strcmp(buf, "USER") == 0) {
                    sess->logged_in = 1;
                    send_reply(sess->ctrl_fd, "230 User logged in.\r\n");
                } else if (strcmp(buf, "PORT") == 0) {
                    handle_port_cmd(sess, cmd_arg);
                } else if (strcmp(buf, "STOR") == 0) {
                    handle_stor_cmd(sess, cmd_arg);
                } else if (strcmp(buf, "RETR") == 0) {
                    handle_retr_cmd(sess, cmd_arg);
                } else if (strcmp(buf, "LIST") == 0) {
                    handle_list_cmd(sess, cmd_arg);
                } else if (strcmp(buf, "MKD") == 0) {
                    handle_mkd_cmd(sess, cmd_arg);
                } else if (strcmp(buf, "TYPE") == 0) {
                    send_reply(sess->ctrl_fd, "200 Type set.\r\n");
                } else if (strcmp(buf, "QUIT") == 0) {
                    send_reply(sess->ctrl_fd, "221 Goodbye.\r\n");
                    goto cleanup;
                } else {
                    send_reply(sess->ctrl_fd, "502 Command not implemented.\r\n");
                }
            }

            size_t consumed = (size_t)(newline - buf) + 1;
            memmove(buf, buf + consumed, buf_len - consumed + 1);
            buf_len -= consumed;
        }

        if (buf_len == sizeof(buf) - 1) {
            buf_len = 0;
            send_reply(sess->ctrl_fd, "500 Line too long.\r\n");
        }
    }

cleanup:
    close(sess->ctrl_fd);
    free(sess);
    return NULL;
}

static int prepare_home_dir(const char *arg_dir, char *out_dir, size_t out_size) {
    char base[PATH_MAX];
    if (arg_dir && *arg_dir != '\0') {
        struct stat st;
        if (stat(arg_dir, &st) < 0) {
            perror("stat home directory");
            return -1;
        }
        if (!S_ISDIR(st.st_mode)) {
            fprintf(stderr, "Home path is not a directory: %s\n", arg_dir);
            return -1;
        }
        if (realpath(arg_dir, base) == NULL) {
            perror("realpath");
            return -1;
        }
    } else {
        if (!getcwd(base, sizeof(base))) {
            perror("getcwd");
            return -1;
        }
    }

    int written = snprintf(out_dir, out_size, "%s", base);
    return (written > 0 && (size_t)written < out_size) ? 0 : -1;
}

int main(int argc, char **argv) {
    int port = DEFAULT_CTRL_PORT;
    if (argc >= 2 && parse_port_arg(argv[1], &port) < 0) {
        fprintf(stderr, "Usage: %s [port] [home_dir]\n", argv[0]);
        return 1;
    }

    char home_dir[PATH_MAX];
    if (prepare_home_dir(argc >= 3 ? argv[2] : NULL, home_dir, sizeof(home_dir)) < 0) {
        fprintf(stderr, "Usage: %s [port] [home_dir]\n", argv[0]);
        return 1;
    }

    signal(SIGPIPE, SIG_IGN);

    int listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd < 0) {
        perror("socket");
        return 1;
    }

    int opt = 1;
    setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons((uint16_t)port);

    if (bind(listen_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("bind");
        close(listen_fd);
        return 1;
    }

    if (listen(listen_fd, 16) < 0) {
        perror("listen");
        close(listen_fd);
        return 1;
    }

    printf("ftpd listening on port %d (home: %s)\n", port, home_dir);

    while (1) {
        struct sockaddr_in cli_addr;
        socklen_t cli_len = sizeof(cli_addr);
        int cli_fd = accept(listen_fd, (struct sockaddr *)&cli_addr, &cli_len);
        if (cli_fd < 0) {
            if (errno == EINTR) continue;
            perror("accept");
            break;
        }

        client_session_t *sess = calloc(1, sizeof(*sess));
        if (!sess) {
            close(cli_fd);
            continue;
        }
        sess->ctrl_fd = cli_fd;
        snprintf(sess->root_dir, sizeof(sess->root_dir), "%s", home_dir);

        pthread_t tid;
        if (pthread_create(&tid, NULL, client_thread, sess) != 0) {
            perror("pthread_create");
            close(cli_fd);
            free(sess);
            continue;
        }
        pthread_detach(tid);
    }

    close(listen_fd);
    return 0;
}