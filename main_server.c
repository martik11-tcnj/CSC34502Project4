
#define _POSIX_C_SOURCE 200809L
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define PORT 1004
#define MAX_CLIENTS 128
#define MAX_ROOMS 64
#define NAME_LEN 32
#define LINE_LEN 2048

typedef struct {
    int used, id;
} Room;

typedef struct Client {
    int fd, room;
    char name[NAME_LEN];
    char ip[INET_ADDRSTRLEN];
    struct Client *next;
} Client;

static Client *clients = NULL;
static Room rooms[MAX_ROOMS];
static int next_room_id = 1;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

/* Send an entire line */
static int send_all(int fd, const char *s) {
    size_t n = strlen(s), off = 0;

    while (off < n) {
        ssize_t k = send(fd, s + off, n - off, MSG_NOSIGNAL);
        if (k <= 0) return -1;
        off += (size_t)k;
    }

    return 0;
}

/* Receive one line */
static int recv_line(int fd, char *buf, size_t cap) {
    size_t n = 0;

    while (n + 1 < cap) {
        char c;
        ssize_t k = recv(fd, &c, 1, 0);

        if (k == 0)
            return n ? (buf[n] = '\0', (int)n) : 0;

        if (k < 0) {
            if (errno == EINTR) continue;
            return -1;
        }

        if (c == '\n') break;
        if (c != '\r') buf[n++] = c;
    }

    buf[n] = '\0';
    return (int)n;
}

static void clean_field(char *s) {
    for (; *s; ++s) {
        if (*s == '|' || *s == '\n' || *s == '\r')
            *s = '_';
    }
}

/* Count clients in a room */
static int room_count(int id) {
    int n = 0;

    for (Client *c = clients; c; c = c->next) {
        if (c->room == id) n++;
    }

    return n;
}

/* Check whether a room exists */
static int room_exists(int id) {
    for (int i = 0; i < MAX_ROOMS; i++) {
        if (rooms[i].used && rooms[i].id == id)
            return 1;
    }

    return 0;
}

/* Create a new room */
static int create_room(void) {
    for (int i = 0; i < MAX_ROOMS; i++) {
        if (!rooms[i].used) {
            rooms[i].used = 1;
            rooms[i].id = next_room_id++;
            return rooms[i].id;
        }
    }

    return -1;
}

/* Remove empty rooms */
static void remove_room_if_empty(int id) {
    if (room_count(id) == 0) {
        for (int i = 0; i < MAX_ROOMS; i++) {
            if (rooms[i].used && rooms[i].id == id)
                rooms[i].used = 0;
        }
    }
}

/* Broadcast to everyone in a room */
static void room_broadcast(int room, const char *msg) {
    for (Client *c = clients; c; c = c->next) {
        if (c->room == room)
            (void)send_all(c->fd, msg);
    }
}

/* Broadcast except to sender */
static void room_broadcast_except(
    int room, int except_fd, const char *msg) {

    for (Client *c = clients; c; c = c->next) {
        if (c->room == room && c->fd != except_fd)
            (void)send_all(c->fd, msg);
    }
}

/* Display connected clients */
static void print_clients(void) {
    printf("\nConnected clients:\n");

    if (!clients)
        printf("  (none)\n");

    for (Client *c = clients; c; c = c->next) {
        printf("  %-20s %-15s Room %d\n",
               c->name, c->ip, c->room);
    }

    printf("------------------------------\n");
    fflush(stdout);
}

/* Prepare room list for clients */
static void make_room_list(char *out, size_t cap) {
    size_t used = (size_t)snprintf(out, cap, "ROOMS|");
    int found = 0;

    for (int i = 0; i < MAX_ROOMS; i++) {
        if (rooms[i].used) {
            int count = room_count(rooms[i].id);

            if (count > 0) {
                int n = snprintf(
                    out + used, cap - used,
                    "%s%d,%d",
                    found ? ";" : "",
                    rooms[i].id, count
                );

                if (n < 0 || (size_t)n >= cap - used)
                    break;

                used += (size_t)n;
                found = 1;
            }
        }
    }

    if (!found)
        snprintf(out + used, cap - used, "NONE");

    strncat(out, "\n", cap - strlen(out) - 1);
}

/* Handle an individual client */
static void *client_thread(void *arg) {
    Client *c = (Client *)arg;
    char line[LINE_LEN], out[LINE_LEN];
    int room = -1;

    if (recv_line(c->fd, line, sizeof line) <= 0)
        goto done;

    char name[NAME_LEN] = {0};
    char mode[16] = {0};
    char roomstr[32] = {0};

    if (sscanf(line, "HELLO|%31[^|]|%15[^|]|%31s",
               name, mode, roomstr) < 2) {
        send_all(c->fd, "ERR|Invalid handshake\n");
        goto done;
    }

    clean_field(name);

    if (!name[0])
        strcpy(name, "Guest");

    /* Client requested the room list */
    if (strcmp(mode, "LIST") == 0) {
        pthread_mutex_lock(&lock);
        make_room_list(out, sizeof out);
        pthread_mutex_unlock(&lock);

        if (send_all(c->fd, out) < 0)
            goto done;

        if (recv_line(c->fd, line, sizeof line) <= 0)
            goto done;

        if (strcmp(line, "SELECT|NEW") == 0)
            room = -2;
        else if (sscanf(line, "SELECT|JOIN|%d", &room) != 1) {
            send_all(c->fd, "ERR|Invalid room selection\n");
            goto done;
        }
    }
    else if (strcmp(mode, "NEW") == 0) {
        room = -2;
    }
    else if (strcmp(mode, "JOIN") == 0) {
        if (sscanf(roomstr, "%d", &room) != 1)
            room = -1;
    }
    else {
        send_all(c->fd, "ERR|Invalid room mode\n");
        goto done;
    }

    pthread_mutex_lock(&lock);

    if (room == -2)
        room = create_room();
    else if (!room_exists(room))
        room = -1;

    if (room < 0) {
        pthread_mutex_unlock(&lock);
        send_all(c->fd,
            "ERR|That room does not exist or the server is full\n");
        goto done;
    }

    c->room = room;
    snprintf(c->name, sizeof(c->name), "%s", name);

    c->next = clients;
    clients = c;

    snprintf(out, sizeof out, "WELCOME|%d\n", room);
    (void)send_all(c->fd, out);

    snprintf(out, sizeof out,
        "SYS|%s (%s) joined the chat room!\n",
        c->name, c->ip);

    room_broadcast(room, out);
    print_clients();

    pthread_mutex_unlock(&lock);

    /* Receive and broadcast messages */
    while (1) {
        int n = recv_line(c->fd, line, sizeof line);

        if (n <= 0)
            break;

        pthread_mutex_lock(&lock);

        snprintf(out, sizeof out,
            "MSG|%s|%s|%.1900s\n",
            c->name, c->ip, line);

        room_broadcast_except(room, c->fd, out);

        pthread_mutex_unlock(&lock);
    }

done:
    pthread_mutex_lock(&lock);

    Client **pp = &clients;

    while (*pp && *pp != c)
        pp = &(*pp)->next;

    if (*pp == c) {
        *pp = c->next;

        if (c->room > 0) {
            snprintf(out, sizeof out,
                "SYS|%s (%s) left the room!\n",
                c->name, c->ip);

            room_broadcast(c->room, out);
            remove_room_if_empty(c->room);
            print_clients();
        }
    }

    pthread_mutex_unlock(&lock);

    close(c->fd);
    free(c);

    return NULL;
}

/* Server entry point */
int main(void) {
    signal(SIGPIPE, SIG_IGN);

    int s = socket(AF_INET, SOCK_STREAM, 0);

    if (s < 0) {
        perror("socket");
        return 1;
    }

    int yes = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof yes);

    struct sockaddr_in a = {0};

    a.sin_family = AF_INET;
    /* Only the SSH daemon on this machine may reach the chat service. */
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = htons(PORT);

    if (bind(s, (struct sockaddr *)&a, sizeof a) < 0) {
        perror("bind");
        close(s);
        return 1;
    }

    if (listen(s, MAX_CLIENTS) < 0) {
        perror("listen");
        close(s);
        return 1;
    }

    printf("Chat server listening on port %d...\n", PORT);
    fflush(stdout);

    for (;;) {
        struct sockaddr_in peer;
        socklen_t len = sizeof peer;

        int fd = accept(s, (struct sockaddr *)&peer, &len);

        if (fd < 0) {
            if (errno == EINTR) continue;
            perror("accept");
            continue;
        }

        Client *c = calloc(1, sizeof *c);

        if (!c) {
            close(fd);
            continue;
        }

        c->fd = fd;
        c->room = -1;

        inet_ntop(AF_INET, &peer.sin_addr,
                  c->ip, sizeof c->ip);

        pthread_t t;

        if (pthread_create(&t, NULL, client_thread, c) != 0) {
            close(fd);
            free(c);
            continue;
        }

        pthread_detach(t);
    }
}
