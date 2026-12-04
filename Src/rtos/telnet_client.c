#include <telnet_client.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <uthash.h>
#include <generics.h>
#include <stream.h>

#define TELNET_TIMEOUT_MS   500     /* Wait for a reply line, or for the socket to accept a command */
#define TELNET_DRAIN_MS     10      /* Quiet time that counts as "nothing more to read" */

/* One connection to the OpenOCD telnet server. Stream receive() hands back whatever has
 * arrived, so bytes not yet consumed by the line reader are kept in rx. */
struct telnetConn
{
    struct Stream *s;               /* NULL when not connected */
    char rx[512];
    size_t rxLen;
    size_t rxPos;
};

static struct telnetConn _conn;
static char _telnetHost[256] = "127.0.0.1";  /* Default host, inherited from -s option */
static int _telnetPort = 4444;               /* Default port, configured via -W option */

struct memCache {
    uint32_t addr;
    uint32_t value;
    uint64_t timestamp;
    UT_hash_handle hh;
};
static struct memCache *_memCache = NULL;

// ====================================================================================================
// Connection helpers
// ====================================================================================================
static void _msToTimeval(int ms, struct timeval *tv)
{
    tv->tv_sec = ms / 1000;
    tv->tv_usec = (ms % 1000) * 1000;
}

static bool _connOpen(struct telnetConn *c, int port)
{
    c->rxLen = 0;
    c->rxPos = 0;
    c->s = streamCreateSocket(_telnetHost, port);
    return c->s != NULL;
}

static void _connClose(struct telnetConn *c)
{
    if (c->s)
    {
        c->s->close(c->s);
        free(c->s);
        c->s = NULL;
    }
    c->rxLen = 0;
    c->rxPos = 0;
}

static bool _connSend(struct telnetConn *c, const void *data, size_t len)
{
    if (!c->s)
        return false;

    struct timeval tv;
    size_t sent;
    _msToTimeval(TELNET_TIMEOUT_MS, &tv);

    return c->s->send(c->s, data, len, &tv, &sent) == TRANSMIT_RESULT_OK;
}

/* Next received byte (0-255), or -1 if nothing arrives within timeout_ms */
static int _connReadByte(struct telnetConn *c, int timeout_ms)
{
    if (c->rxPos < c->rxLen)
        return (unsigned char)c->rx[c->rxPos++];

    if (!c->s)
        return -1;

    struct timeval tv;
    size_t got = 0;
    _msToTimeval(timeout_ms, &tv);

    if (c->s->receive(c->s, c->rx, sizeof(c->rx), &tv, &got) != RECEIVE_RESULT_OK || got == 0)
        return -1;

    c->rxLen = got;
    c->rxPos = 0;
    return (unsigned char)c->rx[c->rxPos++];
}

/* Discard everything buffered or still arriving */
static void _connDrain(struct telnetConn *c)
{
    c->rxLen = 0;
    c->rxPos = 0;

    if (!c->s)
        return;

    char drain[256];
    struct timeval tv;
    size_t got;

    do
    {
        _msToTimeval(TELNET_DRAIN_MS, &tv);
        got = 0;
    } while (c->s->receive(c->s, drain, sizeof(drain), &tv, &got) == RECEIVE_RESULT_OK && got > 0);
}

static int _connReadLine(struct telnetConn *c, char *buffer, int maxlen, int timeout_ms)
{
    int pos = 0;

    while (pos < maxlen - 1)
    {
        int b = _connReadByte(c, timeout_ms);
        if (b < 0)
            break;

        char ch = (char)b;

        if (ch == '\0')
            continue;
        if (b == 0xFF)
        {
            /* Telnet IAC: skip the command and option bytes */
            _connReadByte(c, timeout_ms);
            _connReadByte(c, timeout_ms);
            continue;
        }

        buffer[pos++] = ch;

        if (ch == '\n')
        {
            if (pos > 1 && buffer[pos-2] == '\r')
            {
                buffer[pos-2] = '\n';
                pos--;
            }
            buffer[pos] = '\0';
            return pos;
        }
    }

    buffer[pos] = '\0';
    return pos;
}

// ====================================================================================================
// Public API
// ====================================================================================================
void telnet_set_connection_params(const char *host, int port)
{
    if (host && strlen(host) > 0)
    {
        strncpy(_telnetHost, host, sizeof(_telnetHost) - 1);
        _telnetHost[sizeof(_telnetHost) - 1] = '\0';
    }
    if (port > 0)
    {
        _telnetPort = port;
    }
}

int telnet_connect(int port)
{
    if (_conn.s)
        return 0;

    if (!_connOpen(&_conn, port))
    {
        genericsReport(V_DEBUG, "Failed to connect to %s:%d\n", _telnetHost, port);
        return -1;
    }

    /* Discard the OpenOCD banner */
    _connDrain(&_conn);

    unsigned char no_echo[] = { 255, 251, 1 };
    _connSend(&_conn, no_echo, sizeof(no_echo));

    return 0;
}

void telnet_disconnect(void)
{
    _connClose(&_conn);

    struct memCache *cached, *tmp;
    HASH_ITER(hh, _memCache, cached, tmp)
    {
        HASH_DEL(_memCache, cached);
        free(cached);
    }
    _memCache = NULL;
}

bool telnet_is_connected(void)
{
    return _conn.s != NULL;
}

uint32_t telnet_read_memory_word(uint32_t address)
{
    struct memCache *cached;
    HASH_FIND_INT(_memCache, &address, cached);
    if (cached) {
        return cached->value;
    }

    if (telnet_connect(_telnetPort) < 0)
        return 0xFFFFFFFF;

    char cmd[64];
    snprintf(cmd, sizeof(cmd), "mdw 0x%08x 1\n", address);

    if (!_connSend(&_conn, cmd, strlen(cmd))) {
        fprintf(stderr, "Failed to send telnet command\n");
        telnet_disconnect();
        return 0xFFFFFFFF;
    }

    char line[256];
    uint32_t value = 0xFFFFFFFF;
    int found = 0;
    int lines_read = 0;

    while (lines_read < 5) {
        int len = _connReadLine(&_conn, line, sizeof(line), TELNET_TIMEOUT_MS);
        if (len <= 0)
            break;

        lines_read++;

        if (strstr(line, "mdw"))
            continue;

        char *hex_ptr = strstr(line, "0x");
        if (hex_ptr) {
            uint32_t addr, val;
            if (sscanf(hex_ptr, "0x%x: %x", &addr, &val) == 2) {
                if (addr == address) {
                    value = val;
                    found = 1;
                    break;
                }
            }
        }

        if (strstr(line, "> ") && !hex_ptr)
            break;
    }

    if (found) {
        cached = malloc(sizeof(struct memCache));
        if (cached) {
            cached->addr = address;
            cached->value = value;
            cached->timestamp = genericsTimestampuS();
            HASH_ADD_INT(_memCache, addr, cached);
        }
    }

    return value;
}

char* telnet_read_memory_string(uint32_t address, char *buffer, size_t maxlen) {
    if (!address || !buffer || maxlen < 2)
        return NULL;

    if (telnet_connect(_telnetPort) < 0)
        return NULL;

    char cmd[64];
    int bytes_to_read = 60;
    snprintf(cmd, sizeof(cmd), "mdb 0x%08x %d\n", address, bytes_to_read);

    if (!_connSend(&_conn, cmd, strlen(cmd))) {
        telnet_disconnect();
        return NULL;
    }

    char line[256];
    int found = 0;
    int lines_read = 0;
    size_t out = 0;

    while (lines_read < 5) {
        int len = _connReadLine(&_conn, line, sizeof(line), TELNET_TIMEOUT_MS);
        if (len <= 0)
            break;

        lines_read++;

        if (strstr(line, "mdb"))
            continue;

        uint32_t addr;
        char *ptr = strstr(line, "0x");
        if (ptr && sscanf(ptr, "0x%x:", &addr) == 1 && addr == address) {
            char *colon = strchr(ptr, ':');
            if (colon) {
                colon++;

                while (*colon && out < maxlen - 1) {
                    while (*colon == ' ' || *colon == '\t')
                        colon++;

                    if (!*colon || *colon == '\n' || *colon == '\r')
                        break;

                    unsigned int byte;
                    if (sscanf(colon, "%02x", &byte) != 1)
                        break;

                    buffer[out++] = (char)byte;

                    if (byte == 0)
                        break;

                    colon += 2;
                }
                found = 1;
                break;
            }
        }

        if (strstr(line, "> "))
            break;
    }

    if (found && out > 0) {
        buffer[out] = '\0';
        return buffer;
    }

    return NULL;
}

void telnet_clear_cache_for_tcb(uint32_t tcb_addr) {
    if (!tcb_addr) return;

    struct memCache *cached, *tmp;
    HASH_ITER(hh, _memCache, cached, tmp)
    {
        if (cached->addr >= tcb_addr && cached->addr < (tcb_addr + 256)) {
            HASH_DEL(_memCache, cached);
            free(cached);
        }
    }
}

/* Send one configuration command on the shared connection and discard its reply */
static bool _configCommand(const char *cmd)
{
    char response[1024];

    if (!_connSend(&_conn, cmd, strlen(cmd)))
    {
        telnet_disconnect();
        return false;
    }

    _connReadLine(&_conn, response, sizeof(response), TELNET_TIMEOUT_MS);
    _connDrain(&_conn);
    return true;
}

void telnet_configure_dwt(uint32_t watch_address) {
    if (telnet_connect(_telnetPort) < 0) {
        genericsReport(V_ERROR, "Cannot connect to OpenOCD telnet at %s:%d\n", _telnetHost, _telnetPort);
        return;
    }

    char cmd[256];
    snprintf(cmd, sizeof(cmd), "rtos_dwt_config 0x%08X\n", watch_address);

    if (!_configCommand(cmd)) {
        genericsReport(V_ERROR, "Failed to send DWT configuration to %s:%d\n", _telnetHost, _telnetPort);
        return;
    }

    genericsReport(V_INFO, "Configured DWT comparator 0 to watch 0x%08X\n", watch_address);
}

void telnet_configure_dwt2(uint32_t watch_address) {
    if (telnet_connect(_telnetPort) < 0) {
        genericsReport(V_ERROR, "Cannot connect to OpenOCD telnet at %s:%d for DWT2\n", _telnetHost, _telnetPort);
        return;
    }

    char cmd[256];
    snprintf(cmd, sizeof(cmd), "rtos_dwt2_config 0x%08X\n", watch_address);

    if (!_configCommand(cmd)) {
        genericsReport(V_ERROR, "Failed to send DWT2 configuration to %s:%d\n", _telnetHost, _telnetPort);
        return;
    }

    genericsReport(V_INFO, "Configured DWT comparator 1 to watch 0x%08X (data write with value)\n", watch_address);
}

void telnet_configure_exception_trace(bool enable) {
    /* Always use a fresh connection for exception trace config */
    struct telnetConn tmp = { 0 };

    if (!_connOpen(&tmp, _telnetPort)) {
        genericsReport(V_ERROR, "Cannot connect to %s:%d for exception trace\n", _telnetHost, _telnetPort);
        return;
    }

    /* Wait for and clear the OpenOCD banner */
    char response[1024];
    _connReadLine(&tmp, response, sizeof(response), TELNET_TIMEOUT_MS);

    const char *cmd = enable ? "exception_trace_enable\n" : "exception_trace_disable\n";
    genericsReport(V_INFO, "TELNET: Sending command: %s", cmd);

    if (_connSend(&tmp, cmd, strlen(cmd))) {
        genericsReport(V_INFO, "TELNET: Sent exception trace command (%zu bytes)\n", strlen(cmd));
        _connReadLine(&tmp, response, sizeof(response), TELNET_TIMEOUT_MS);
        genericsReport(V_INFO, "TELNET: Response: %s", response);
    }

    _connClose(&tmp);
}
