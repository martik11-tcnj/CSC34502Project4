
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
#include <time.h>
#include <unistd.h>
#include <libssh/libssh.h>

#define PORT 1004
#define LINE_LEN 2048
#define MAX_USERS 128

static int sockfd;
static volatile int connected = 1;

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
        ssize_t k = send(sockfd, s + o, n - o, MSG_NOSIGNAL);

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
        ssize_t k = recv(sockfd, &c, 1, 0);

        if (k == 0)
            return n ? (b[n] = '\0', (int)n) : 0;

        if (k < 0) {
            if (errno == EINTR) continue;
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

/* Receive messages from server */
static void *receiver(void *unused) {
    (void)unused;

    char line[LINE_LEN];

    while (connected) {
        int n = recv_line(line, sizeof line);

        if (n <= 0)
            break;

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
            break;
        }

        fflush(stdout);
    }

    connected = 0;
    return NULL;
}

static void usage(const char *p) {
    fprintf(stderr,
        "Usage: %s server-ip [new|room-number]\n", p);
}

/* Client entry point */
int main(int argc, char **argv) {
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

    /* Resolve server address */
    struct addrinfo hints = {0};
    struct addrinfo *res = NULL;

    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;

    int e = getaddrinfo(argv[1], "1004", &hints, &res);

    if (e) {
        fprintf(stderr, "Could not resolve server: %s\n",
                gai_strerror(e));
        return 1;
    }

    sockfd = socket(res->ai_family,
                    res->ai_socktype,
                    res->ai_protocol);

    if (sockfd < 0 ||
        connect(sockfd, res->ai_addr, res->ai_addrlen) < 0) {

        perror("connect");
        freeaddrinfo(res);

        if (sockfd >= 0)
            close(sockfd);

        return 1;
    }

    freeaddrinfo(res);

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
        perror("send");
        close(sockfd);
        return 1;
    }

    /* Display and process room selection */
    if (!strcmp(mode, "LIST")) {
        if (recv_line(line, sizeof line) <= 0) {
            fprintf(stderr, "Server closed connection.\n");
            close(sockfd);
            return 1;
        }

        if (strncmp(line, "ROOMS|", 6)) {
            fprintf(stderr, "%s\n", line);
            close(sockfd);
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
                close(sockfd);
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
                    close(sockfd);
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
        close(sockfd);
        return 1;
    }

    if (strncmp(line, "WELCOME|", 8)) {
        fprintf(stderr, "%s\n", line);
        close(sockfd);
        return 1;
    }

    int room_id = atoi(line + 8);

    printf("Connected to %s with room number %d\n",
           argv[1], room_id);

    printf("Type messages and press Enter. "
           "Press Enter on an empty line to leave.\n");

    /* Start receiving thread */
    pthread_t tid;

    if (pthread_create(&tid, NULL, receiver, NULL) != 0) {
        perror("pthread_create");
        close(sockfd);
        return 1;
    }

    /* Main thread sends messages */
    char input[LINE_LEN];

    while (connected && fgets(input, sizeof input, stdin)) {
        input[strcspn(input, "\r\n")] = 0;

        if (!input[0])
            break;

        printf("\033[1m*%s*\033[0m\n", input);

        char out[LINE_LEN + 2];

        snprintf(out, sizeof out, "%s\n", input);

        if (send_line(out) < 0)
            break;
    }

    connected = 0;

    shutdown(sockfd, SHUT_RDWR);
    pthread_join(tid, NULL);
    close(sockfd);

    printf("Disconnected.\n");

    return 0;
}
