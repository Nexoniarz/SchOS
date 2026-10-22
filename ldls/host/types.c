// SPDX-License-Identifier: GPL-2.0-or-later
//
// ldls-types -- ask a kernel's BTF where its fields are.
//
// docs/architecture/ldls.md, rule 3½. This is the tool that proves the layouts
// LDLS needs can be read from the kernel the user already has, rather than
// written into our source from theirs.
//
//     ldls-types /sys/kernel/btf/vmlinux pci_driver probe id_table
//     ldls-types /sys/kernel/btf/vmlinux --need
//
// `--need` prints every offset the PCI path needs at once, which is both a
// test and the thing cmd/ldlsd consumes.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../btf.h"

static unsigned char *
slurp(const char *path, unsigned long long *len)
{
  FILE *f = fopen(path, "rb");
  unsigned char *buf;
  long n;

  if (!f) return 0;
  if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return 0; }
  n = ftell(f);
  if (n <= 0) { fclose(f); return 0; }
  rewind(f);
  buf = malloc((size_t)n);
  if (!buf) { fclose(f); return 0; }
  if (fread(buf, 1, (size_t)n, f) != (size_t)n) { free(buf); fclose(f); return 0; }
  fclose(f);
  *len = (unsigned long long)n;
  return buf;
}

static int
show(struct btf *b, const char *type, const char *member)
{
  unsigned int off, size;
  int id = btf_find(b, type, BTF_KIND_STRUCT);

  if (!id)
    id = btf_find(b, type, BTF_KIND_UNION);
  if (!id) {
    printf("  %-22s %-22s  (no such struct)\n", type, member ? member : "");
    return 1;
  }
  if (!member) {
    printf("  %-22s %-22s  sizeof = %u\n", type, "", btf_type_size(b, id));
    return 0;
  }
  if (btf_member_off(b, id, member, &off, &size) < 0) {
    printf("  %-22s %-22s  %s\n", type, member, btf_err(b));
    return 1;
  }
  printf("  %-22s %-22s  offset %5u  size %u\n", type, member, off, size);
  return 0;
}

// Every layout the PCI path needs to get from init_module to probe().
static const struct { const char *type, *member; } needed[] = {
  { "pci_driver",     0            },
  { "pci_driver",     "name"       },
  { "pci_driver",     "id_table"   },
  { "pci_driver",     "probe"      },
  { "pci_driver",     "remove"     },
  { "pci_device_id",  0            },
  { "pci_device_id",  "vendor"     },
  { "pci_device_id",  "device"     },
  { "pci_device_id",  "subvendor"  },
  { "pci_device_id",  "subdevice"  },
  { "pci_device_id",  "class"      },
  { "pci_device_id",  "class_mask" },
  { "pci_device_id",  "driver_data"},
  { "pci_dev",        0            },
  { "pci_dev",        "vendor"     },
  { "pci_dev",        "device"     },
  { "pci_dev",        "devfn"      },
  { "pci_dev",        "irq"        },
  { "pci_dev",        "resource"   },
  { "resource",       0            },
  { "resource",       "start"      },
  { "resource",       "end"        },
  { "resource",       "flags"      },
};

int
main(int argc, char **argv)
{
  struct btf b;
  unsigned char *img;
  unsigned long long len;
  unsigned int *off;
  long n;
  int i, bad = 0;

  if (argc < 2) {
    fprintf(stderr, "usage: ldls-types <btf-file> [--need | <struct> [member...]]\n");
    return 2;
  }

  img = slurp(argv[1], &len);
  if (!img) { fprintf(stderr, "ldls-types: cannot read %s\n", argv[1]); return 1; }

  n = btf_count(img, len);
  if (n < 0) { fprintf(stderr, "ldls-types: %s is not BTF\n", argv[1]); return 1; }

  off = calloc((size_t)n + 2, sizeof(unsigned int));
  if (!off) { fprintf(stderr, "ldls-types: out of memory\n"); return 1; }

  if (btf_open(&b, img, len, off, (unsigned int)n + 2) < 0) {
    fprintf(stderr, "ldls-types: %s\n", btf_err(&b));
    return 1;
  }

  printf("%s\n  %ld types, %u bytes of strings\n\n", argv[1], n, b.str_len);

  if (argc == 2 || strcmp(argv[2], "--need") == 0) {
    printf("  what the PCI path needs\n");
    for (i = 0; i < (int)(sizeof(needed) / sizeof(needed[0])); i++)
      bad += show(&b, needed[i].type, needed[i].member);
    if (bad)
      printf("\n  %d of %d not found -- this kernel's BTF cannot drive probe()\n",
             bad, (int)(sizeof(needed) / sizeof(needed[0])));
    else
      printf("\n  all present\n");
    return bad ? 1 : 0;
  }

  if (argc == 3)
    return show(&b, argv[2], 0);
  for (i = 3; i < argc; i++)
    bad += show(&b, argv[2], argv[i]);
  return bad ? 1 : 0;
}
