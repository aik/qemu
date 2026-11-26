/*
 * QEMU SEV-TIO: device evidence from the host kernel attestation interface
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef I386_SEV_TIO_ATT_H
#define I386_SEV_TIO_ATT_H

#define SEV_TIO_ATT_NONCE_LEN           32

typedef struct SevTioAtt SevTioAtt;

/*
 * Find the VMM object service attestation endpoint of a DSM (a device
 * BDF in sysfs notation, such as 0000:c1:00.0) and open it.
 * Returns NULL if the DSM has no such endpoint.
 */
SevTioAtt *sev_tio_att_open(const char *dsm_bdf);
void sev_tio_att_close(SevTioAtt *att);

/*
 * Refresh and read the measurements for @nonce (SEV_TIO_ATT_NONCE_LEN bytes).
 * Returns the length stored in @buf or -errno.
 */
ssize_t sev_tio_att_get_measurements(SevTioAtt *att, const uint8_t *nonce,
                                     uint8_t *buf, size_t len);

/* Refresh and read the interface report */
ssize_t sev_tio_att_get_report(SevTioAtt *att, uint8_t *buf, size_t len);

/* Read the certificate chain (concatenated DER) of the authenticated slot */
ssize_t sev_tio_att_get_certificates(SevTioAtt *att, uint8_t *buf, size_t len);

#endif
