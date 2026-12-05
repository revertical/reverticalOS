/* Intel 8254x (PRO/1000) ethernet driver - polling mode.
 *
 * VirtualBox's default adapter is the 82540EM, so this is the one that makes
 * the VM's NAT network reachable.  Transmit and receive use the classic
 * legacy descriptor rings; interrupts stay masked and net_poll() drains the
 * receive ring once per desktop frame.
 */

#include "e1000.h"
#include "net.h"
#include "pci.h"
#include "io.h"
#include "timer.h"
#include "serial.h"
#include "string.h"

#define REG_CTRL   0x0000
#define REG_STATUS 0x0008
#define REG_EECD   0x0010
#define REG_EERD   0x0014
#define REG_ICR    0x00C0
#define REG_IMS    0x00D0
#define REG_IMC    0x00D8
#define REG_RCTL   0x0100
#define REG_TCTL   0x0400
#define REG_RDBAL  0x2800
#define REG_RDBAH  0x2804
#define REG_RDLEN  0x2808
#define REG_RDH    0x2810
#define REG_RDT    0x2818
#define REG_TDBAL  0x3800
#define REG_TDBAH  0x3804
#define REG_TDLEN  0x3808
#define REG_TDH    0x3810
#define REG_TDT    0x3818
#define REG_MTA    0x5200
#define REG_RAL    0x5400
#define REG_RAH    0x5404

#define CTRL_RST   0x04000000u
#define CTRL_SLU   0x00000040u
#define CTRL_ASDE  0x00000020u

#define RCTL_EN    0x00000002u
#define RCTL_SBP   0x00000004u
#define RCTL_UPE   0x00000008u
#define RCTL_MPE   0x00000010u
#define RCTL_BAM   0x00008000u
#define RCTL_SECRC 0x04000000u

#define TCTL_EN    0x00000002u
#define TCTL_PSP   0x00000008u
#define TCTL_CT    0x00000100u

#define TX_COUNT 8
#define RX_COUNT 16
#define RX_SIZE  2048

/* Every Intel integrated/pro/desktop gigabit controller the legacy descriptor
   rings drive correctly.  Laptop parts (I218-LM in the Latitude E7250, I219-V
   in newer machines) are included; without them a real laptop reports
   "Ethernet down" even though the adapter is right there on the bus. */
static const u16 e1000_ids[] = {
    0x1000, 0x1001, 0x1004, 0x1008, 0x1009, 0x100C, 0x100D, 0x100E,
    0x100F, 0x1010, 0x1011, 0x1012, 0x1013, 0x1015, 0x1016, 0x1017,
    0x1018, 0x1019, 0x101A, 0x101D, 0x1026, 0x1027, 0x1028, 0x105E,
    0x105F, 0x1060, 0x1075, 0x1076, 0x1077, 0x1078, 0x1079, 0x107A,
    0x107B, 0x107C, 0x108A, 0x1096, 0x1098, 0x10B5, 0x10B9, 0x10BA,
    0x10BB, 0x10BC, 0x10BD, 0x10BF, 0x10C0, 0x10C2, 0x10C3, 0x10C4,
    0x10C5, 0x10C9, 0x10CA, 0x10CB, 0x10CC, 0x10CD, 0x10CE, 0x10D0,
    0x10D1, 0x10D3, 0x10D5, 0x10D6, 0x10D9, 0x10DA, 0x10DB, 0x10DC,
    0x10DE, 0x10DF, 0x10E1, 0x10E4, 0x10E5, 0x10E6, 0x10E7, 0x10E8,
    0x10EA, 0x10EB, 0x10EF, 0x10F6, 0x150A, 0x150C, 0x150D, 0x1510,
    0x1511, 0x1512, 0x1516, 0x1521, 0x1522, 0x1523, 0x1524, 0x1525,
    0x1526, 0x1527, 0x1533, 0x1534, 0x1535, 0x1536, 0x1537, 0x1538,
    0x1539, 0x153A, 0x153B, 0x1559, 0x155A, 0x155C, 0x1560, 0x1561,
    0x1562, 0x1563, 0x1564, 0x1565, 0x1566, 0x1567, 0x1568, 0x1569,
    0x156A, 0x156B, 0x156C, 0x156D, 0x156E, 0x156F, 0x1570, 0x1571,
    0x1572, 0x1573, 0x15A0, 0x15A1, 0x15A2, 0x15A3, 0x15A4, 0x15A5,
    0x15B7, 0x15B8, 0x15B9, 0x15BB, 0x15BC, 0x15BD, 0x15BE, 0x15C2,
    0x15C3, 0x15C4, 0x15C5, 0x15C6, 0x15C7, 0x15C8, 0x15D6, 0x15D7,
    0x15D8, 0x15E3, 0x15E4, 0x15E5, 0x15F4, 0x15F5, 0x15F6, 0x15F9,
    0x15FA, 0x15FB, 0x0D4E, 0x0D4F, 0x0D50, 0x0D53, 0x0D55, 0x0D5A,
    0x0D5B,
};

static int e1000_supported(u16 id)
{
    for (unsigned i = 0; i < sizeof(e1000_ids) / sizeof(e1000_ids[0]); i++)
        if (e1000_ids[i] == id)
            return 1;
    return 0;
}

typedef struct {
    u64 addr;
    u16 len;
    u8  cso;
    u8  cmd;
    u8  status;
    u8  css;
    u16 special;
} __attribute__((packed)) E1000Desc;

static volatile u32 *mmio;
static int present;
static int tx_index, rx_index;
static u8 mac[6];

static E1000Desc tx_ring[TX_COUNT] __attribute__((aligned(16)));
static E1000Desc rx_ring[RX_COUNT] __attribute__((aligned(16)));
static u8 tx_buf[TX_COUNT][RX_SIZE] __attribute__((aligned(16)));
static u8 rx_buf[RX_COUNT][RX_SIZE] __attribute__((aligned(16)));

static NetIf eth;
static u64 link_check_ms;
static u8 last_link;

static inline void reg_write(u32 reg, u32 value)
{
    mmio[reg / 4] = value;
    __asm__ volatile ("" ::: "memory");
}

static inline u32 reg_read(u32 reg)
{
    u32 value = mmio[reg / 4];
    __asm__ volatile ("" ::: "memory");
    return value;
}

static u16 eeprom_read(int address)
{
    reg_write(REG_EERD, ((u32)(address & 0xFF) << 8) | 1u);
    for (int i = 0; i < 100000; i++) {
        u32 v = reg_read(REG_EERD);
        if (v & 0x10u)
            return (u16)(v >> 16);
    }
    return 0;
}

/* The device writes DD into the descriptor behind our back, so the read has
   to be volatile: without it the compiler may hoist the load out of the wait
   loop and never see the completion. */
static int tx_dd(int i)
{
    return (int)(((volatile E1000Desc *)tx_ring)[i].status & 0x01u);
}

/* Is descriptor i free for a new frame?
 *
 * VirtualBox's e1000 accepts frames and advances TDH but never writes the DD
 * bit back, so waiting for DD alone declared every send failed and, worse,
 * never freed a slot: after the ring filled once (eight frames, which is
 * DHCP plus a handshake) every later send returned -1 without transmitting.
 * Pages loaded until the ring ran dry and then everything - DNS, TCP, TLS -
 * timed out.  TDH is authoritative either way: descriptors before it are
 * done. */
static int tx_slot_free(int i)
{
    if (tx_dd(i))
        return 1;
    u32 head = reg_read(REG_TDH) % TX_COUNT;
    u32 tail = reg_read(REG_TDT) % TX_COUNT;
    u32 pending = (tail + TX_COUNT - head) % TX_COUNT;
    u32 ahead = (u32)((i + TX_COUNT - (int)head) % TX_COUNT);
    return ahead >= pending;
}

static int e1000_send(NetIf *ifp, const void *frame, u32 len)
{
    (void)ifp;
    if (!present || len > RX_SIZE)
        return -1;

    int i = tx_index;
    if (!tx_slot_free(i)) {
        /* Only wait when the ring is genuinely full. */
        int guard = 0;
        for (; guard < 2000000; guard++) {
            if (tx_slot_free(i))
                break;
        }
        if (guard == 2000000)
            return -1;
    }

    memcpy(tx_buf[i], frame, len);
    tx_ring[i].addr = (u64)(uintptr_t)tx_buf[i];
    tx_ring[i].len = (u16)len;
    tx_ring[i].cmd = 0x0B;               /* EOP | IFCS | RS */
    tx_ring[i].status = 0;
    tx_ring[i].cso = 0;
    tx_ring[i].css = 0;
    tx_ring[i].special = 0;

    tx_index = (i + 1) % TX_COUNT;
    reg_write(REG_TDT, (u32)tx_index);

    /* No wait for completion here: the next send checks the slot it wants,
       so the frame is already queued and the device keeps working while the
       caller carries on. */
    return 0;
}

/* Read the carrier state straight from the device status register.  Virtual
   and real switches both report it here, including a cable that was plugged
   in after the driver loaded. */
static int e1000_read_link(void)
{
    if (!present || !mmio)
        return 0;
    return (reg_read(REG_STATUS) & 0x02u) ? 1 : 0;
}

void e1000_poll(void)
{
    if (!present)
        return;

    u64 now = timer_ms();
    if (now - link_check_ms >= 250) {
        link_check_ms = now;
        u8 up = (u8)e1000_read_link();
        if (up != last_link) {
            last_link = up;
            eth.link = up;
            serial_write("e1000: link ");
            serial_write(up ? "up" : "down");
            serial_write("\r\n");
        }
    }

    for (int guard = 0; guard < RX_COUNT; guard++) {
        volatile E1000Desc *d = &rx_ring[rx_index];
        u16 status = d->status;
        if (!(status & 0x01u))
            break;
        u32 len = d->len;
        if ((status & 0x02u) && len >= 14 && len <= RX_SIZE)
            netif_input(&eth, rx_buf[rx_index], len);
        d->status = 0;
        reg_write(REG_RDT, (u32)rx_index);
        rx_index = (rx_index + 1) % RX_COUNT;
    }
}

int e1000_present(void) { return present; }

static void serial_byte(u8 v)
{
    static const char hex[] = "0123456789abcdef";
    serial_putc(hex[v >> 4]);
    serial_putc(hex[v & 0xF]);
}

int e1000_init(void)
{
    int bus = -1, dev = -1, func = -1;
    u16 devid = 0;

    present = 0;
    /* Walk the whole PCI space: an Intel ethernet controller can sit behind a
       bridge on a bus above 0 and it is not always function 0. */
    for (int b = 0; b < PCI_BUSES && bus < 0; b++) {
        for (int d = 0; d < 32 && bus < 0; d++) {
            for (int f = 0; f < 8; f++) {
                u32 id = pci_read32(b, d, f, 0);
                if ((id & 0xFFFFu) == 0xFFFFu || (id & 0xFFFFu) != 0x8086u)
                    continue;
                u8 base = PCI_CLASS_BASE(pci_read32(b, d, f, PCI_CLASS));
                u16 did = (u16)(id >> 16);
                if (base != 0x02 || !e1000_supported(did))
                    continue;
                bus = b; dev = d; func = f; devid = did;
                break;
            }
        }
    }
    if (bus < 0)
        return -1;

    u32 bar = pci_read32(bus, dev, func, PCI_BAR0);
    if (bar & 0x1u)                    /* I/O mapped, unsupported */
        return -1;
    u32 mmio_base = bar & 0xFFFFFFF0u;
    if (!mmio_base)
        return -1;

    u16 cmd = pci_read16(bus, dev, func, PCI_COMMAND);
    pci_write16(bus, dev, func, PCI_COMMAND, (u16)(cmd | 0x0006u));

    mmio = (volatile u32 *)(uintptr_t)mmio_base;

    reg_write(REG_IMC, 0xFFFFFFFFu);
    reg_write(REG_CTRL, reg_read(REG_CTRL) | CTRL_RST);
    timer_delay_ms(10);
    for (int i = 0; i < 1000; i++) {
        if (!(reg_read(REG_CTRL) & CTRL_RST))
            break;
        timer_delay_ms(1);
    }
    reg_write(REG_IMC, 0xFFFFFFFFu);
    reg_write(REG_CTRL, reg_read(REG_CTRL) | CTRL_SLU | CTRL_ASDE);
    timer_delay_ms(5);

    for (int i = 0; i < 128; i++)
        reg_write(REG_MTA + i * 4, 0);

    u32 ral = reg_read(REG_RAL);
    u32 rah = reg_read(REG_RAH);
    if (rah & 0x80000000u) {
        mac[0] = (u8)ral; mac[1] = (u8)(ral >> 8);
        mac[2] = (u8)(ral >> 16); mac[3] = (u8)(ral >> 24);
        mac[4] = (u8)rah; mac[5] = (u8)(rah >> 8);
    } else {
        for (int i = 0; i < 3; i++) {
            u16 w = eeprom_read(i);
            mac[i * 2] = (u8)w;
            mac[i * 2 + 1] = (u8)(w >> 8);
        }
        reg_write(REG_RAL, (u32)mac[0] | ((u32)mac[1] << 8) |
                            ((u32)mac[2] << 16) | ((u32)mac[3] << 24));
        reg_write(REG_RAH, (u32)mac[4] | ((u32)mac[5] << 8) | 0x80000000u);
    }

    int any = 0;
    for (int i = 0; i < 6; i++) any |= mac[i];
    if (!any) {
        /* Locally administered fallback so the stack still has an address. */
        mac[0] = 0x02; mac[1] = 0x52; mac[2] = 0x56;
        mac[3] = 0x4F; mac[4] = 0x53; mac[5] = 0x01;
    }

    memset(tx_ring, 0, sizeof(tx_ring));
    memset(rx_ring, 0, sizeof(rx_ring));
    tx_index = rx_index = 0;

    /* All transmit descriptors start out free (DD set). */
    for (int i = 0; i < TX_COUNT; i++)
        tx_ring[i].status = 0x01;

    reg_write(REG_TDBAL, (u32)(uintptr_t)tx_ring);
    reg_write(REG_TDBAH, 0);
    reg_write(REG_TDLEN, sizeof(tx_ring));
    reg_write(REG_TDH, 0);
    reg_write(REG_TDT, 0);
    reg_write(REG_TCTL, TCTL_EN | TCTL_PSP | TCTL_CT);

    for (int i = 0; i < RX_COUNT; i++) {
        rx_ring[i].addr = (u64)(uintptr_t)rx_buf[i];
        rx_ring[i].status = 0;
    }
    reg_write(REG_RDBAL, (u32)(uintptr_t)rx_ring);
    reg_write(REG_RDBAH, 0);
    reg_write(REG_RDLEN, sizeof(rx_ring));
    reg_write(REG_RDH, 0);
    reg_write(REG_RDT, (u32)(RX_COUNT - 1));
    reg_write(REG_RCTL, RCTL_EN | RCTL_SBP | RCTL_BAM | RCTL_SECRC |
                        RCTL_MPE);

    memset(&eth, 0, sizeof(eth));
    memcpy(eth.name, "eth0", 5);
    memcpy(eth.mac, mac, 6);
    eth.send = e1000_send;
    eth.up = 1;
    net_register(&eth);

    present = 1;
    last_link = (u8)e1000_read_link();
    eth.link = last_link;
    link_check_ms = timer_ms();
    serial_write("e1000: MAC ");
    for (int i = 0; i < 6; i++) {
        serial_byte(mac[i]);
        if (i != 5)
            serial_write(":");
    }
    serial_write(" link ");
    serial_write(last_link ? "up" : "down");
    serial_write(" id ");
    serial_byte((u8)(devid >> 8));
    serial_byte((u8)devid);
    serial_write("\r\n");
    return 0;
}
