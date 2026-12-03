
#define _DEFAULT_SOURCE
#define _POSIX_C_SOURCE 200809L
#include <arpa/inet.h>
#include <errno.h>
#include <netdb.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/select.h>
#include <time.h>
#include <unistd.h>
#include <libssh/libssh.h>

#define PORT 1004
#define LINE_LEN 2048
#define MAX_USERS 128

static ssh_session session;
static ssh_channel channel;
static int connected = 1;

typedef struct {
    char name[64];
    char ip[64];
    int color;
} UserColor;

static UserColor users[MAX_USERS];
static int user_count = 0;

/* Assign a unique color to each user */
static int color_for(const char *name, const char *ip) {
    for (int i = 0; i < user_count; i++) {
        if (!strcmp(users[i].name, name) &&
            !strcmp(users[i].ip, ip))
            return users[i].color;
    }

    int used[256] = {0};

    for (int i = 0; i < user_count; i++)
        used[users[i].color] = 1;

    int start = 16 + rand() % 240;
    int pick = -1;

    for (int j = 0; j < 240; j++) {
        int k = 16 + ((start - 16 + j) % 240);

        if (!used[k]) {
            pick = k;
            break;
        }
    }

    if (pick < 0)
        pick = start;

    if (user_count < MAX_USERS) {
        snprintf(users[user_count].name,
                 sizeof users[user_count].name, "%s", name);

        snprintf(users[user_count].ip,
                 sizeof users[user_count].ip, "%s", ip);

        users[user_count].color = pick;
        user_count++;
    }

    return pick;
}

/* Send complete message */
static int send_line(const char *s) {
    size_t n = strlen(s), o = 0;

    while (o < n) {
        int k = ssh_channel_write(channel, s + o, (uint32_t)(n - o));

        if (k <= 0)
            return -1;

        o += (size_t)k;
    }

    return 0;
}

/* Receive complete line */
static int recv_line(char *b, size_t cap) {
    size_t n = 0;

    while (n + 1 < cap) {
        char c;
        int k = ssh_channel_read(channel, &c, 1, 0);

        if (k == 0)
            return n ? (b[n] = '\0', (int)n) : 0;

        if (k < 0) {
            return -1;
        }

        if (c == '\n')
            break;

        if (c != '\r')
            b[n++] = c;
    }

    b[n] = '\0';
    return (int)n;
}

/* Display available rooms */
static void show_room_list(const char *line) {
    printf("\nServer says following options are available:\n\n");

    const char *p = strchr(line, '|');

    if (!p) return;

    p++;

    if (!strcmp(p, "NONE")) {
        printf("No rooms are currently available. "
               "A new room will be created.\n");
        return;
    }

    char copy[LINE_LEN];
    snprintf(copy, sizeof copy, "%s", p);

    char *save = NULL;

    for (char *tok = strtok_r(copy, ";", &save);
         tok;
         tok = strtok_r(NULL, ";", &save)) {

        int id, count;

        if (sscanf(tok, "%d,%d", &id, &count) == 2) {
            printf("Room %d: %d %s\n",
                   id, count,
                   count == 1 ? "person" : "people");
        }
    }
}

/* Display one complete line received through the SSH channel. */
static void display_message(const char *line) {
        if (!strncmp(line, "SYS|", 4)) {
            printf("\n%s\n", line + 4);
        }
        else if (!strncmp(line, "MSG|", 4)) {
            char name[64] = {0};
            char ip[64] = {0};
            char msg[LINE_LEN] = {0};

            if (sscanf(line + 4,
                "%63[^|]|%63[^|]|%2047[^\n]",
                name, ip, msg) >= 2) {

                int c = color_for(name, ip);

                printf("\n\033[38;5;%dm[ %s ]\033[0m %s\n",
                       c, name, msg);
            }
        }
        else if (!strncmp(line, "ERR|", 4)) {
            fprintf(stderr, "Server: %s\n", line + 4);
            connected = 0;
        }

    fflush(stdout);
}

/* Close the forwarding channel and SSH connection on every exit path. */
static void close_tunnel(void) {
    if (channel) {
        ssh_channel_send_eof(channel);
        ssh_channel_close(channel);
        ssh_channel_free(channel);
        channel = NULL;
    }
    if (session) {
        ssh_disconnect(session);
        ssh_free(session);
        session = NULL;
    }
}

static void usage(const char *p) {
    fprintf(stderr,
        "Usage: %s server-ip [new|room-number]\n", p);
}

/* Client entry point */
int main(int argc, char **argv) {
    /* Keep select() and terminal input in sync. */
    setvbuf(stdin, NULL, _IONBF, 0);
    srand((unsigned)time(NULL) ^ (unsigned)getpid());
    signal(SIGPIPE, SIG_IGN);

    if (argc < 2 || argc > 3) {
        usage(argv[0]);
        return 1;
    }

    /* Ask for username */
    char username[64];

    printf("Type your user name: ");
    fflush(stdout);

    if (!fgets(username, sizeof username, stdin))
        return 1;

    username[strcspn(username, "\r\n")] = 0;

    if (!username[0])
        strcpy(username, "Guest");

    for (char *p = username; *p; p++) {
        if (*p == '|' || *p == '\n' || *p == '\r')
            *p = '_';
    }

    /* Authenticate to the server's SSH daemon, then forward to the local
       chat listener. The SSH account name may differ from the chat name. */
    char ssh_user[128];
    printf("SSH user name: ");
    fflush(stdout);
    if (!fgets(ssh_user, sizeof ssh_user, stdin)) return 1;
    ssh_user[strcspn(ssh_user, "\r\n")] = 0;
    if (!ssh_user[0]) return 1;

    session = ssh_new();
    if (!session) return 1;
    if (ssh_options_set(session, SSH_OPTIONS_HOST, argv[1]) != SSH_OK ||
        ssh_options_set(session, SSH_OPTIONS_USER, ssh_user) != SSH_OK ||
        ssh_connect(session) != SSH_OK) {
        fprintf(stderr, "SSH connection failed: %s\n", ssh_get_error(session));
        close_tunnel();
        return 1;
    }

    /* Require a previously trusted host key, as with the ssh command. */
    if (ssh_session_is_known_server(session) != SSH_KNOWN_HOSTS_OK) {
        fprintf(stderr, "SSH host key is not trusted. Connect with ssh first "
                        "and verify the server's host key.\n");
        close_tunnel();
        return 1;
    }

    if (ssh_userauth_publickey_auto(session, NULL, NULL) != SSH_AUTH_SUCCESS) {
        char *password = getpass("SSH password: ");
        if (!password || ssh_userauth_password(session, NULL, password) != SSH_AUTH_SUCCESS) {
            fprintf(stderr, "SSH authentication failed: %s\n", ssh_get_error(session));
            close_tunnel();
            return 1;
        }
    }
    channel = ssh_channel_new(session);
    if (!channel || ssh_channel_open_forward(channel, "127.0.0.1", PORT,
                                               "127.0.0.1", 0) != SSH_OK) {
        fprintf(stderr, "SSH port forwarding failed: %s\n", ssh_get_error(session));
        close_tunnel();
        return 1;
    }

    /* Determine room selection mode */
    char hello[256];
    char line[LINE_LEN];

    const char *mode = "LIST";
    const char *room = "";

    if (argc == 3) {
        if (!strcmp(argv[2], "new")) {
            mode = "NEW";
        }
        else {
            mode = "JOIN";
            room = argv[2];
        }
    }

    snprintf(hello, sizeof hello,
             "HELLO|%s|%s|%s\n",
             username, mode, room);

    if (send_line(hello) < 0) {
        fprintf(stderr, "SSH send failed: %s\n", ssh_get_error(session));
        close_tunnel();
        return 1;
    }

    /* Display and process room selection */
    if (!strcmp(mode, "LIST")) {
        if (recv_line(line, sizeof line) <= 0) {
            fprintf(stderr, "Server closed connection.\n");
            close_tunnel();
            return 1;
        }

        if (strncmp(line, "ROOMS|", 6)) {
            fprintf(stderr, "%s\n", line);
            close_tunnel();
            return 1;
        }

        show_room_list(line);

        if (strstr(line, "|NONE")) {
            strcpy(line, "new");
        }
        else {
            char choice[64];

            printf("\nChoose the room number or "
                   "type [new] to create a new room: ");

            fflush(stdout);

            if (!fgets(choice, sizeof choice, stdin)) {
                close_tunnel();
                return 1;
            }

            choice[strcspn(choice, "\r\n")] = 0;

            if (!strcmp(choice, "new")) {
                strcpy(line, "new");
            }
            else {
                char *end;
                long id = strtol(choice, &end, 10);

                if (*choice == 0 || *end || id <= 0) {
                    fprintf(stderr, "Invalid room number.\n");
                    close_tunnel();
                    return 1;
                }

                snprintf(line, sizeof line, "%ld", id);
            }
        }

        if (!strcmp(line, "new")) {
            send_line("SELECT|NEW\n");
        }
        else {
            char sel[LINE_LEN + 14];

            snprintf(sel, sizeof sel,
                     "SELECT|JOIN|%s\n", line);

            send_line(sel);
        }
    }

    /* Receive room assignment */
    if (recv_line(line, sizeof line) <= 0) {
        fprintf(stderr, "Server closed connection.\n");
        close_tunnel();
        return 1;
    }

    if (strncmp(line, "WELCOME|", 8)) {
        fprintf(stderr, "%s\n", line);
        close_tunnel();
        return 1;
    }

    int room_id = atoi(line + 8);

    printf("Connected to %s with room number %d\n",
           argv[1], room_id);

    printf("Type messages and press Enter. "
           "Press Enter on an empty line to leave.\n");

    /* One thread owns the SSH session. Poll it alongside terminal input so
       simultaneous incoming messages and typing do not share libssh state. */
    char input[LINE_LEN];
    char incoming[LINE_LEN];
    size_t used = 0;
    while (connected) {
        int available = ssh_channel_poll_timeout(channel, 0, 0);
        if (available == SSH_ERROR) break;
        if (available == 0 && (ssh_channel_is_eof(channel) ||
                               ssh_channel_is_closed(channel))) break;
        if (available > 0) {
            char data[512];
            int n = ssh_channel_read(channel, data,
                                     available < (int)sizeof data ? available : (int)sizeof data, 0);
            if (n <= 0) break;
            for (int i = 0; i < n; i++) {
                if (data[i] == '\n') {
                    incoming[used] = 0;
                    display_message(incoming);
                    used = 0;
                } else if (data[i] != '\r' && used + 1 < sizeof incoming) {
                    incoming[used++] = data[i];
                }
            }
            continue;
        }

        fd_set readfds;
        struct timeval timeout = {0, 100000};
        FD_ZERO(&readfds);
        FD_SET(STDIN_FILENO, &readfds);
        int ready = select(STDIN_FILENO + 1, &readfds, NULL, NULL, &timeout);
        if (ready < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (ready == 0) continue;
        if (!fgets(input, sizeof input, stdin)) break;
        input[strcspn(input, "\r\n")] = 0;
        if (!input[0]) break;
        printf("\033[1m*%s*\033[0m\n", input);
        char out[LINE_LEN + 2];
        snprintf(out, sizeof out, "%s\n", input);
        if (send_line(out) < 0) break;
    }

    close_tunnel();
    printf("Disconnected.\n");
    return 0;
}
