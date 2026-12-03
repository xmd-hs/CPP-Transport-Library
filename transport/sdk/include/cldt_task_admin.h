#ifndef CLDT_TASK_ADMIN_H
#define CLDT_TASK_ADMIN_H

/*
 * Optional middleware task-center HTTP helper.
 *
 * This is NOT part of the transfer Client SDK runtime dependency:
 *   - Transfer apps link only cldt_client_sdk and talk CLDT on the data port.
 *   - Middleware ops / demos may additionally compile cldt_task_admin.c and
 *     query/cancel tasks on the status port.
 *   - cloud_disk_server and Server SDK work without this header.
 */

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum cldt_task_admin_status
{
    CLDT_TASK_ADMIN_OK = 0,
    CLDT_TASK_ADMIN_INVALID_ARGUMENT = 1,
    CLDT_TASK_ADMIN_CONNECT_FAILED = 2,
    CLDT_TASK_ADMIN_HTTP_ERROR = 3,
    CLDT_TASK_ADMIN_IO_ERROR = 4,
    CLDT_TASK_ADMIN_TOO_LARGE = 5,
    CLDT_TASK_ADMIN_TIMEOUT = 6
};

typedef struct cldt_task_admin
{
    char host[256];
    uint16_t port;
    char bearer_token[288];
    uint32_t timeout_ms;
} cldt_task_admin;

void cldt_task_admin_init(cldt_task_admin *admin);
int cldt_task_admin_set_endpoint(cldt_task_admin *admin,
                                 const char *host,
                                 uint16_t port,
                                 const char *bearer_token);
/* response_body receives a NUL-terminated HTTP body on success. */
int cldt_task_admin_list(const cldt_task_admin *admin,
                         uint64_t cursor,
                         uint32_t limit,
                         const char *state,
                         char *response_body,
                         size_t response_capacity,
                         int *http_status);
int cldt_task_admin_get(const cldt_task_admin *admin,
                        const char *task_id,
                        char *response_body,
                        size_t response_capacity,
                        int *http_status);
int cldt_task_admin_cancel(const cldt_task_admin *admin,
                           const char *task_id,
                           char *response_body,
                           size_t response_capacity,
                           int *http_status);

#ifdef __cplusplus
}
#endif

#endif
