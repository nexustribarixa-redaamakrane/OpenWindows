/* owsh_seed.c - Test-image owsh provisioner.
 *
 * Linked ONLY into test images that want a full OWSH shell present on volume.
 * Provides strong OwDiskSeedTestOwsh() overriding the weak default in
 * storage/owdisk.c. OWSH is the full PowerShell-styled shell; OWRS remains the
 * restricted rescue shell.
 */
#include "../inc/ow_types.h"
#include "../inc/ow_kprintf.h"
#include "../storage/owdisk.h"
#include "../emergency/owsh_image.h"
#include <stdint.h>
#include <stdbool.h>

bool OwDiskSeedTestOwsh(void) {
    uint32_t inode = 0;
    OW_STATUS st = OwFsOwfsCreate(OW_SHELL_EXEC_NAME, &inode);

    if (st == OW_SUCCESS) {
        st = OwFsOwfsWrite(OW_SHELL_EXEC_NAME, g_owsh_image, OWSH_IMAGE_SIZE);
    }
    if (st == OW_SUCCESS) {
        ow_kprintf("[OWSH] test image: seeded owsh.owx (ino %u, %u bytes)\r\n",
                   (unsigned)inode, (unsigned)OWSH_IMAGE_SIZE);
        return true;
    }
    ow_kprintf("[OWSH] test image: failed to seed owsh.owx (code 0x%X)\r\n",
               (unsigned)st);
    return false;
}
