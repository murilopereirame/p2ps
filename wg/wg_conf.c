/* Parse a wg-quick style config file. */
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "wg_conf.h"
#include "wg_os.h"

static void trim(char *s)
{
    char *p = s, *e;
    while (*p && isspace((unsigned char)*p))
        p++;
    memmove(s, p, strlen(p) + 1);
    e = s + strlen(s);
    while (e > s && isspace((unsigned char)e[-1]))
        *--e = '\0';
}

static uint32_t prefix_mask(int prefix)
{
    uint32_t host = prefix <= 0 ? 0 : (prefix >= 32 ? 0xffffffffu : ~(0xffffffffu >> prefix));
    uint8_t b[4] = { (uint8_t)(host >> 24), (uint8_t)(host >> 16),
                     (uint8_t)(host >> 8), (uint8_t)host };
    uint32_t be;   /* network byte order */
    memcpy(&be, b, 4);
    return be;
}

/* "10.0.0.2/24" -> ip, prefix. Return 0, 1 for an IPv6 entry, -1 if bad. */
static int parse_cidr(char *s, uint32_t *ip, int *prefix, int def_prefix)
{
    char *slash;
    trim(s);
    if (strchr(s, ':'))
        return 1;
    slash = strchr(s, '/');
    *prefix = def_prefix;
    if (slash) {
        char *end;
        long p;
        *slash = '\0';
        p = strtol(slash + 1, &end, 10);
        if (*end || p < 0 || p > 32)
            return -1;
        *prefix = (int)p;
    }
    return wg_os_parse_ipv4(s, ip);
}

int wg_conf_allows(const wg_conf *c, uint32_t ip_be)
{
    int i;
    for (i = 0; i < c->n_allowed; i++)
        if ((ip_be & c->allowed[i].mask) == (c->allowed[i].ip & c->allowed[i].mask))
            return 1;
    return 0;
}

#define FAIL(...) do { snprintf(err, errlen, __VA_ARGS__); fclose(f); return -1; } while (0)

int wg_conf_load(const char *path, wg_conf *c, char *err, size_t errlen)
{
    char line[1024];
    int section = 0, peers = 0, have_addr = 0, lineno = 0;
    FILE *f = fopen(path, "r");

    memset(c, 0, sizeof(*c));
    if (!f) {
        snprintf(err, errlen, "cannot open %s", path);
        return -1;
    }
    while (fgets(line, sizeof(line), f)) {
        char *eq, *key, *val, *hash;
        lineno++;
        if ((hash = strchr(line, '#')) != NULL)
            *hash = '\0';
        trim(line);
        if (!line[0])
            continue;
        if (line[0] == '[') {
            if (strcasecmp(line, "[Interface]") == 0) {
                section = 1;
            } else if (strcasecmp(line, "[Peer]") == 0) {
                section = 2;
                if (++peers > 1)
                    FAIL("%s: only one [Peer] is supported", path);
            } else {
                section = 0;
            }
            continue;
        }
        if (!(eq = strchr(line, '=')))
            continue;
        *eq = '\0';
        key = line;
        val = eq + 1;
        trim(key);
        trim(val);

        if (section == 1 && strcasecmp(key, "PrivateKey") == 0) {
            snprintf(c->private_key, sizeof(c->private_key), "%s", val);
        } else if (section == 1 && strcasecmp(key, "Address") == 0) {
            char *tok, *save = NULL;
            for (tok = strtok_r(val, ",", &save); tok && !have_addr; tok = strtok_r(NULL, ",", &save)) {
                int r = parse_cidr(tok, &c->address, &c->prefix, 32);
                if (r < 0)
                    FAIL("%s line %d: bad Address", path, lineno);
                if (r == 0)
                    have_addr = 1;
            }
        } else if (section == 1 && strcasecmp(key, "DNS") == 0) {
            char *tok, *save = NULL;
            for (tok = strtok_r(val, ",", &save); tok && !c->dns; tok = strtok_r(NULL, ",", &save)) {
                trim(tok);
                wg_os_parse_ipv4(tok, &c->dns);   /* search domains are skipped */
            }
        } else if (section == 1 && strcasecmp(key, "ListenPort") == 0) {
            c->listen_port = (uint16_t)atoi(val);
        } else if (section == 1 && strcasecmp(key, "MTU") == 0) {
            c->mtu = atoi(val);
        } else if (section == 2 && strcasecmp(key, "PublicKey") == 0) {
            snprintf(c->public_key, sizeof(c->public_key), "%s", val);
        } else if (section == 2 && strcasecmp(key, "PresharedKey") == 0) {
            snprintf(c->preshared_key, sizeof(c->preshared_key), "%s", val);
        } else if (section == 2 && strcasecmp(key, "Endpoint") == 0) {
            char *colon = strrchr(val, ':');
            char *host = val;
            if (!colon)
                FAIL("%s line %d: Endpoint needs host:port", path, lineno);
            *colon = '\0';
            if (host[0] == '[') {   /* [v6]:port */
                FAIL("%s line %d: IPv6 Endpoint is not supported", path, lineno);
            }
            snprintf(c->endpoint_host, sizeof(c->endpoint_host), "%s", host);
            c->endpoint_port = (uint16_t)atoi(colon + 1);
        } else if (section == 2 && strcasecmp(key, "AllowedIPs") == 0) {
            char *tok, *save = NULL;
            for (tok = strtok_r(val, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
                uint32_t ip;
                int prefix, r = parse_cidr(tok, &ip, &prefix, 32);
                if (r < 0)
                    FAIL("%s line %d: bad AllowedIPs entry", path, lineno);
                if (r == 1)
                    continue;
                if (c->n_allowed == WG_CONF_MAX_ALLOWED)
                    FAIL("%s: at most %d AllowedIPs entries", path, WG_CONF_MAX_ALLOWED);
                c->allowed[c->n_allowed].mask = prefix_mask(prefix);
                c->allowed[c->n_allowed].ip = ip & c->allowed[c->n_allowed].mask;
                c->n_allowed++;
            }
        } else if (section == 2 && strcasecmp(key, "PersistentKeepalive") == 0) {
            c->keepalive = strcasecmp(val, "off") == 0 ? 0 : atoi(val);
        }
    }
    fclose(f);

    if (!c->private_key[0])
        return snprintf(err, errlen, "%s: [Interface] has no PrivateKey", path), -1;
    if (!have_addr)
        return snprintf(err, errlen, "%s: [Interface] has no IPv4 Address", path), -1;
    if (!peers || !c->public_key[0])
        return snprintf(err, errlen, "%s: no [Peer] with a PublicKey", path), -1;
    if (!c->endpoint_host[0] || !c->endpoint_port)
        return snprintf(err, errlen, "%s: the [Peer] has no Endpoint", path), -1;
    if (!c->n_allowed)
        return snprintf(err, errlen, "%s: the [Peer] has no IPv4 AllowedIPs", path), -1;
    return 0;
}
