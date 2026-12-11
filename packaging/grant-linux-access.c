#define _GNU_SOURCE
#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/capability.h>
#include <linux/posix_acl.h>
#include <linux/posix_acl_xattr.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <sys/xattr.h>
#include <unistd.h>

static struct posix_acl_xattr_entry entry(uint16_t tag, uint16_t permission, uint32_t id)
{
    return (struct posix_acl_xattr_entry){htole16(tag), htole16(permission), htole32(id)};
}

int main(int argc, char **argv)
{
    if (argc != 3 || geteuid() != 0) return 2;

    char *end;
    errno = 0;
    unsigned long uid = strtoul(argv[1], &end, 10);
    if (errno || *end != '\0' || uid < 1 || uid > 65535) return 2;

    // Keep nfqws root-owned and executable only by root and the approved UID.
    // The mask permits the named ACL entry but the owning group gets no access.
    const uint32_t undefined = (uint32_t)ACL_UNDEFINED_ID;
    struct {
        struct posix_acl_xattr_header header;
        struct posix_acl_xattr_entry entries[5];
    } acl = {
        {htole32(POSIX_ACL_XATTR_VERSION)},
        {
            entry(ACL_USER_OBJ, ACL_READ | ACL_EXECUTE, undefined),
            entry(ACL_USER, ACL_READ | ACL_EXECUTE, (uint32_t)uid),
            entry(ACL_GROUP_OBJ, 0, undefined),
            entry(ACL_MASK, ACL_READ | ACL_EXECUTE, undefined),
            entry(ACL_OTHER, 0, undefined),
        }
    };

    int file = open(argv[2], O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
    struct stat status;
    if (file < 0 || fstat(file, &status) != 0 || !S_ISREG(status.st_mode) ||
        status.st_uid != 0 || status.st_nlink != 1 || (status.st_mode & 0077) != 0) {
        fprintf(stderr, "Zapret runtime is not a private, root-owned regular file.\n");
        return 1;
    }
    if (fsetxattr(file, "system.posix_acl_access", &acl, sizeof(acl), 0) != 0) {
        perror("Grant access to Zapret runtime");
        return 1;
    }

    // Let the approved user run nfqws with its two network capabilities.
    // This also avoids a dependency on the system setcap utility.
    struct vfs_cap_data capabilities = {
        .magic_etc = htole32(VFS_CAP_REVISION_2 | VFS_CAP_FLAGS_EFFECTIVE),
        .data = {{ .permitted = htole32((1U << CAP_NET_ADMIN) | (1U << CAP_NET_RAW)) }}
    };
    if (fsetxattr(file, "security.capability", &capabilities, sizeof(capabilities), 0) != 0) {
        perror("Set Zapret network capabilities");
        return 1;
    }
    return close(file) == 0 ? 0 : 1;
}
