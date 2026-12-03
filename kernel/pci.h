#ifndef RVOS_PCI_H
#define RVOS_PCI_H

#include "types.h"

#define PCI_VENDOR 0
#define PCI_DEVICE 2
#define PCI_COMMAND 4
/* Offset 0x08 is a single 32-bit register.  Reading it returns, little
   endian, the four bytes at 0x08..0x0B:

       bits  0-7   revision id
       bits  8-15  programming interface
       bits 16-23  sub-class
       bits 24-31  base class

   PCI_CLASS is only the aligned offset to read; decode it with the macros
   below.  Testing bits 16-23 for the base class silently compares against
   the sub-class instead, which is why every "is this a network controller"
   check used to miss. */
#define PCI_CLASS 9
#define PCI_CLASS_REV(v)    ((u8)((v) & 0xFFu))
#define PCI_CLASS_PROGIF(v) ((u8)(((v) >> 8) & 0xFFu))
#define PCI_CLASS_SUB(v)    ((u8)(((v) >> 16) & 0xFFu))
#define PCI_CLASS_BASE(v)   ((u8)(((v) >> 24) & 0xFFu))

#define PCI_BAR0 0x10
#define PCI_BAR1 0x14

/* Buses are walked 0..PCI_BUSES-1.  A wireless or Ethernet controller is
   normally behind a PCIe root port on bus 1-5, so 32 is generous and still
   only costs 8 KiB config reads. */
#define PCI_BUSES 32

u32  pci_read32(int bus, int dev, int func, int off);
void pci_write32(int bus, int dev, int func, int off, u32 value);
u16  pci_read16(int bus, int dev, int func, int off);
void pci_write16(int bus, int dev, int func, int off, u16 value);

/* Find the first device matching an optional vendor/device/class mask.
   Pass 0xFFFF for vendor/device and 0xFF for class to ignore a field. */
int pci_find(u16 vendor, u16 device, u8 cls, int *bus, int *dev, int *func);
int pci_find_class(u8 base, u8 sub, u8 prog_if,
                   int *bus, int *dev, int *func);

#endif
