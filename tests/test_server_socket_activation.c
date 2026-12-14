#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "../src/server.h"
#include "../src/vm_backend.h"

static atomic_int clone_started;
static atomic_int finish_clone;

static int slow_clone(const char *vm, const char *uuid, const char *name,
                      vm_clone_tpm_t tpm, const char *location, char **directory,
                      vm_clone_progress_fn progress)
{
    (void)vm;
    (void)uuid;
    (void)name;
    (void)tpm;
    (void)location;
    progress(VM_CLONE_COPYING, 8388608);
    atomic_store(&clone_started, 1);
    while (!atomic_load(&finish_clone))
        usleep(1000);
    *directory = strdup("/tmp/copy");
    return *directory ? 0 : -1;
}

static int make_listening_socket(void)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    assert(fd >= 0);

    int one = 1;
    assert(setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one)) == 0);

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;

    assert(bind(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    assert(listen(fd, 16) == 0);
    return fd;
}

static void test_server_stop_preserves_socket_activation_fd(void)
{
    int fd = make_listening_socket();

    assert(server_start_fd(fd, ".", "qemu:///system") == 0);
    server_stop();

    assert(fcntl(fd, F_GETFD) != -1);
    close(fd);

    printf("  PASS: test_server_stop_preserves_socket_activation_fd\n");
}

static int send_request(int listener, const char *request)
{
    struct sockaddr_in addr;
    socklen_t size = sizeof(addr);
    assert(getsockname(listener, (struct sockaddr *)&addr, &size) == 0);
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    assert(fd >= 0);
    assert(connect(fd, (struct sockaddr *)&addr, size) == 0);
    assert(send(fd, request, strlen(request), 0) == (ssize_t)strlen(request));
    return fd;
}

static int read_response(int fd, int timeout_ms, char *response, size_t capacity)
{
    struct pollfd wait = {.fd = fd, .events = POLLIN};
    size_t length = 0;
    while (length + 1 < capacity && poll(&wait, 1, timeout_ms) == 1) {
        ssize_t count = recv(fd, response + length, capacity - length - 1, 0);
        if (count <= 0)
            break;
        length += (size_t)count;
    }
    response[length] = '\0';
    int status = 0;
    sscanf(response, "HTTP/%*s %d", &status);
    return status;
}

static void test_server_answers_requests_during_clone(void)
{
    vm_backend_t backend = {.vm_clone = slow_clone};
    backend_set(&backend);
    int listener = make_listening_socket();
    assert(server_start_fd(listener, ".", "qemu:///system") == 0);

    int clone = send_request(listener,
        "POST /api/vms/source/clone HTTP/1.1\r\nHost: localhost\r\n"
        "X-QSWM-VM-Operation: 1\r\nContent-Type: application/x-www-form-urlencoded\r\n"
        "Content-Length: 18\r\nConnection: close\r\n\r\nuuid=u&new_name=vm");
    for (int i = 0; i < 1000 && !atomic_load(&clone_started); i++)
        usleep(1000);
    assert(atomic_load(&clone_started));

    int ping = send_request(listener, "GET /api/ping HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
    char response[1024];
    int ping_status = read_response(ping, 400, response, sizeof(response));
    assert(ping_status == 200);
    int progress = send_request(listener,
        "GET /api/vms/source/clone/progress?name=vm HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
    assert(read_response(progress, 400, response, sizeof(response)) == 200);
    assert(strstr(response, "{\"stage\":\"copying\",\"bytesWritten\":8388608}"));
    int start = send_request(listener,
        "POST /api/vms/source/start HTTP/1.1\r\nHost: localhost\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
    assert(read_response(start, 400, response, sizeof(response)) == 409);
    assert(server_idle_seconds() == 0);
    atomic_store(&finish_clone, 1);
    assert(read_response(clone, 1000, response, sizeof(response)) == 200);
    close(ping);
    close(progress);
    close(start);
    close(clone);
    server_stop();
    close(listener);
    backend_set(NULL);
    printf("  PASS: test_server_answers_requests_during_clone\n");
}

int main(void)
{
    printf("Running socket activation server tests...\n");
    test_server_stop_preserves_socket_activation_fd();
    test_server_answers_requests_during_clone();
    printf("All %d tests passed!\n", 2);
    return 0;
}
