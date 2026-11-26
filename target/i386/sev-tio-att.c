/*
 * QEMU SEV-TIO: device evidence from the host kernel attestation interface
 *
 * A small self-contained client of the CTLV "ctlv-attestation-spdm" family
 * (Documentation/userspace-api/ctlv.rst and Documentation/ctlv/specs/ in the
 * Linux kernel). It talks to the VMM object service endpoint which the host
 * kernel registers for the DSM, /dev/attestation/attestationN.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include <dirent.h>
#include <sys/ioctl.h>
#include "sev-tio-att.h"

/* CTLV transport, include/uapi/ctlv/ctlv.h */
struct ctlv_hdr {
    uint32_t len;
    uint32_t flags;
    uint64_t type;
};

struct ctlv_op_exec {
    uint32_t size;
    uint32_t flags;
    uint64_t op_id;
    uint64_t request;
    uint64_t reply;
    uint32_t request_len;
    uint32_t reply_len;
    uint64_t generation;
    uint64_t cursor;
};

#define CTLV_ALIGN(l)           (((l) + 7) & ~7u)
#define CTLV_HDR_F_RECORD       (1u << 0)
#define CTLV_IOC_OP_EXEC        _IO(0xBB, 0x00)
#define CTLV_TYPE(fam, rec, fld) \
    (((uint64_t)(fam) << 48) | ((uint64_t)(rec) << 16) | (uint64_t)(fld))
#define CTLV_OP(fam, op)        (((uint64_t)(fam) << 48) | (uint64_t)(op))

#define CTLV_FAMILY_ROOT                0
#define CTLV_FAMILY_ATTESTATION         1
#define CTLV_FAMILY_ATTESTATION_SPDM    3

/* blob record, include/uapi/ctlv/ctlv_gen.h */
#define CTLV_BLOB_TYPE_VA       1
#define CTLV_T_BLOB_TYPE        CTLV_TYPE(CTLV_FAMILY_ROOT, 0x00010000, 1)
#define CTLV_T_BLOB_ADDRESS     CTLV_TYPE(CTLV_FAMILY_ROOT, 0x00010000, 2)
#define CTLV_T_BLOB_LENGTH      CTLV_TYPE(CTLV_FAMILY_ROOT, 0x00010000, 5)

/* include/uapi/ctlv/ctlv_attestation_gen.h, ctlv_attestation_spdm_gen.h */
#define ATT_OP_DEVICE_GET       CTLV_OP(CTLV_FAMILY_ATTESTATION, 1)
#define SPDM_OP_SPDM_GET        CTLV_OP(CTLV_FAMILY_ATTESTATION_SPDM, 2)

#define SPDM_T(rec, fld)        CTLV_TYPE(CTLV_FAMILY_ATTESTATION_SPDM, rec, fld)
#define T_DEVICE_INFO_ROLE              SPDM_T(0x00010000, 3)
#define T_SPDM_STATE_DEVICE_GENERATION  SPDM_T(0x00020000, 1)
#define T_SPDM_STATE_SELECTED_SLOT      SPDM_T(0x00020000, 3)
#define T_SPDM_GET_OBJECT               SPDM_T(0x80020000, 2)
#define T_SPDM_GET_OBJECT_DEVICE_GENERATION SPDM_T(0x80022000, 1)
#define T_SPDM_GET_OBJECT_ID            SPDM_T(0x80022000, 2)
#define T_SPDM_GET_OBJECT_DATA          SPDM_T(0x80022000, 3)
#define T_SPDM_GET_OBJECT_NONCE         SPDM_T(0x80022000, 5)
#define T_SPDM_GET_OBJECT_RESULT_LENGTH SPDM_T(0xc0022000, 3)

/* device-info role: 2 is the VMM object service */
#define SPDM_ROLE_OBJECT_SERVICE        2

/* Object IDs: 0..7 certificate slots, 9 measurements, 10 report */
#define OBJ_MEASUREMENTS        9
#define OBJ_REPORT              10

/* Large enough for any reply of the operations used here */
#define REPLY_LEN               (64 * 1024)
#define REQUEST_LEN             512

struct SevTioAtt {
    int fd;
};

typedef struct {
    uint8_t buf[REQUEST_LEN];
    size_t off;
} CtlvBuf;

static size_t b_put(CtlvBuf *b, uint64_t type, uint32_t flags,
                    const void *payload, size_t plen)
{
    size_t start = b->off, total = CTLV_ALIGN(sizeof(struct ctlv_hdr) + plen);
    struct ctlv_hdr *h = (struct ctlv_hdr *)(b->buf + start);

    assert(start + total <= sizeof(b->buf));
    memset(b->buf + start, 0, total);
    h->len = sizeof(*h) + plen;
    h->flags = flags;
    h->type = type;
    if (plen) {
        memcpy(h + 1, payload, plen);
    }
    b->off += total;
    return start;
}

static void b_u64(CtlvBuf *b, uint64_t type, uint64_t v)
{
    b_put(b, type, 0, &v, sizeof(v));
}

static size_t b_begin(CtlvBuf *b, uint64_t type)
{
    return b_put(b, type, CTLV_HDR_F_RECORD, NULL, 0);
}

/* A record's length counts its children with their padding */
static void b_end(CtlvBuf *b, size_t start)
{
    ((struct ctlv_hdr *)(b->buf + start))->len = b->off - start;
}

/* Find the first scalar of 8 bytes of @type anywhere below @h */
static bool find_u64(const struct ctlv_hdr *h, uint64_t type, uint64_t *val)
{
    const char *end = (const char *)h + h->len;
    const struct ctlv_hdr *c;

    if (!(h->flags & CTLV_HDR_F_RECORD)) {
        if (h->type == type && h->len == sizeof(*h) + sizeof(*val)) {
            memcpy(val, h + 1, sizeof(*val));
            return true;
        }
        return false;
    }

    for (c = h + 1; (const char *)(c + 1) <= end;
         c = (const struct ctlv_hdr *)((const char *)c + CTLV_ALIGN(c->len))) {
        if (c->len < sizeof(*c) || (const char *)c + c->len > end) {
            return false;
        }
        if (find_u64(c, type, val)) {
            return true;
        }
    }
    return false;
}

/* The caller frees the reply; the root is checked to fit in what was read */
static int att_exec(SevTioAtt *att, uint64_t op, CtlvBuf *req,
                    struct ctlv_hdr **reply)
{
    struct ctlv_op_exec ex = { .size = sizeof(ex), .op_id = op };
    struct ctlv_hdr *rep = g_malloc0(REPLY_LEN);

    ((struct ctlv_hdr *)req->buf)->len = req->off;
    ex.request = (uintptr_t)req->buf;
    ex.request_len = req->off;
    ex.reply = (uintptr_t)rep;
    ex.reply_len = REPLY_LEN;

    if (ioctl(att->fd, CTLV_IOC_OP_EXEC, &ex) < 0) {
        int ret = -errno;

        g_free(rep);
        return ret;
    }
    if (rep->len < sizeof(*rep) || rep->len > REPLY_LEN) {
        g_free(rep);
        return -EPROTO;
    }
    *reply = rep;
    return 0;
}

static void req_root(CtlvBuf *b)
{
    b->off = 0;
    b_put(b, 0 /* CTLV_TYPE_ROOT */, CTLV_HDR_F_RECORD, NULL, 0);
}

/* spdm-get without a request: the generation and the authenticated slot */
static int att_get_state(SevTioAtt *att, uint64_t *generation, uint64_t *slot)
{
    CtlvBuf b;
    struct ctlv_hdr *rep;
    int ret;

    req_root(&b);
    ret = att_exec(att, SPDM_OP_SPDM_GET, &b, &rep);
    if (ret) {
        return ret;
    }
    if (!find_u64(rep, T_SPDM_STATE_DEVICE_GENERATION, generation)) {
        ret = -EPROTO;
    }
    /* Absent when nothing is authenticated yet, slot 0 then */
    if (!find_u64(rep, T_SPDM_STATE_SELECTED_SLOT, slot)) {
        *slot = 0;
    }
    g_free(rep);
    return ret;
}

static ssize_t att_get_object(SevTioAtt *att, uint32_t id,
                              const uint8_t *nonce, uint8_t *buf, size_t len)
{
    uint64_t generation, slot, outlen;
    CtlvBuf b;
    struct ctlv_hdr *rep;
    size_t obj, blob;
    int ret;

    ret = att_get_state(att, &generation, &slot);
    if (ret) {
        return ret;
    }
    if (id == UINT32_MAX) {
        /* The certificates of the authenticated slot */
        id = slot;
    }

    req_root(&b);
    obj = b_begin(&b, T_SPDM_GET_OBJECT);
    b_u64(&b, T_SPDM_GET_OBJECT_DEVICE_GENERATION, generation);
    b_u64(&b, T_SPDM_GET_OBJECT_ID, id);
    blob = b_begin(&b, T_SPDM_GET_OBJECT_DATA);
    b_u64(&b, CTLV_T_BLOB_TYPE, CTLV_BLOB_TYPE_VA);
    b_u64(&b, CTLV_T_BLOB_ADDRESS, (uintptr_t)buf);
    b_u64(&b, CTLV_T_BLOB_LENGTH, len);
    b_end(&b, blob);
    if (nonce) {
        b_put(&b, T_SPDM_GET_OBJECT_NONCE, 0, nonce, SEV_TIO_ATT_NONCE_LEN);
    }
    b_end(&b, obj);

    ret = att_exec(att, SPDM_OP_SPDM_GET, &b, &rep);
    if (ret) {
        return ret;
    }
    if (!find_u64(rep, T_SPDM_GET_OBJECT_RESULT_LENGTH, &outlen) ||
        outlen > len) {
        ret = -EPROTO;
    } else {
        ret = outlen;
    }
    g_free(rep);
    return ret;
}

ssize_t sev_tio_att_get_measurements(SevTioAtt *att, const uint8_t *nonce,
                                     uint8_t *buf, size_t len)
{
    return att_get_object(att, OBJ_MEASUREMENTS, nonce, buf, len);
}

ssize_t sev_tio_att_get_report(SevTioAtt *att, uint8_t *buf, size_t len)
{
    return att_get_object(att, OBJ_REPORT, NULL, buf, len);
}

ssize_t sev_tio_att_get_certificates(SevTioAtt *att, uint8_t *buf, size_t len)
{
    return att_get_object(att, UINT32_MAX, NULL, buf, len);
}

static bool att_is_object_service(int fd)
{
    SevTioAtt att = { .fd = fd };
    CtlvBuf b;
    struct ctlv_hdr *rep;
    uint64_t role;
    bool ret = false;

    req_root(&b);
    if (att_exec(&att, ATT_OP_DEVICE_GET, &b, &rep)) {
        return false;
    }
    if (find_u64(rep, T_DEVICE_INFO_ROLE, &role) &&
        role == SPDM_ROLE_OBJECT_SERVICE) {
        ret = true;
    }
    g_free(rep);
    return ret;
}

SevTioAtt *sev_tio_att_open(const char *dsm_bdf)
{
    g_autofree char *dir = g_strdup_printf("/sys/bus/pci/devices/%s/attestation",
                                           dsm_bdf);
    struct dirent *de;
    DIR *d = opendir(dir);
    SevTioAtt *att = NULL;

    if (!d) {
        return NULL;
    }

    /* The endpoints of the device are its children: host and object service */
    while (!att && (de = readdir(d))) {
        g_autofree char *node = NULL;
        int fd;

        if (strncmp(de->d_name, "attestation", strlen("attestation"))) {
            continue;
        }
        node = g_strdup_printf("/dev/attestation/%s", de->d_name);
        fd = open(node, O_RDONLY | O_CLOEXEC);
        if (fd < 0) {
            continue;
        }
        if (!att_is_object_service(fd)) {
            close(fd);
            continue;
        }
        att = g_new0(SevTioAtt, 1);
        att->fd = fd;
    }
    closedir(d);

    return att;
}

void sev_tio_att_close(SevTioAtt *att)
{
    if (att) {
        close(att->fd);
        g_free(att);
    }
}
