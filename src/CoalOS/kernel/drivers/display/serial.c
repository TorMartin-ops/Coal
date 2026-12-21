/**
 * @file serial.c
 * @brief 16550 UART driver (see serial.h).
 */
#include <kernel/drivers/display/serial.h>
#include <kernel/drivers/display/terminal.h>
#include <kernel/drivers/pic.h>
#include <kernel/drivers/wait.h>
#include <kernel/drivers/timer/clock.h>
#include <kernel/cpu/idt.h>
#include <kernel/cpu/percpu.h>
#include <kernel/lib/port_io.h>
#include <kernel/sync/spinlock.h>

#define UART_THR 0 /* data (DLAB=0) / divisor low (DLAB=1) */
#define UART_IER 1
#define UART_FCR 2
#define UART_IIR 2
#define UART_LCR 3
#define UART_MCR 4
#define UART_LSR 5
#define UART_MSR 6
#define UART_SCR 7

#define IER_RX     0x01
#define IER_TX     0x02
#define IER_STATUS 0x04
#define LSR_DR     0x01
#define LSR_THRE   0x20
#define LSR_TEMT   0x40     /* transmitter empty: FIFO and shift register */
#define IIR_NONE   0x01
#define IIR_ID     0x0E
#define IIR_THRE   0x02
#define IIR_RX     0x04
#define IIR_RX_TMO 0x0C
#define IIR_LINE   0x06

#define UART_FIFO_DEPTH 16
#define RING_SIZE       2048 /* TX ring, power of two */
#define RX_RING_SIZE    8192 /* RX ring: a task may be busy for a while between reads */
#define FLUSH_MAX_NS    2000000000ull /* a power-off waits at most this long per port (115200 baud: a full ring takes ~180 ms) */

typedef struct {
    uint16_t base;
    uint8_t  irq;
    bool     present;
    bool     irq_mode;
    bool     rx_stalled;        /* ring full: bytes wait in the UART, which holds the sender back */
    volatile int owner;         /* CPU that holds the port (rings, IER, THR): -1 free, -2 the boot CPU before per-CPU data */
    uint8_t  rx[RX_RING_SIZE];
    uint8_t  tx[RING_SIZE];
    volatile uint32_t rx_head, rx_tail; /* free-running indices */
    volatile uint32_t tx_head, tx_tail;
    drv_waitq_t rx_wait;
} uart_t;

static uart_t g_uart[2] = {
    [SERIAL_COM1] = { .base = 0x3F8, .irq = 4, .owner = -1 },
    [SERIAL_COM2] = { .base = 0x2F8, .irq = 3, .owner = -1 },
};

/* The port lock. Writers on any CPU, the kernel log and the interrupt handler (always on the boot CPU: the 8259 sends
 * every device interrupt there) all move tx_head/tx_tail and write IER and THR. Without the lock a writer's "TX
 * interrupt on" and a concurrent handler's "ring empty, TX interrupt off" could land in the wrong order: the bytes then
 * stay in the ring with no interrupt to send them. Like the log lock it holds the owner's CPU id, so an NMI on the
 * holder (the stall dump writes the log) goes through instead of waiting for itself. Interrupts are off while it is held.
 * Returns whether this call took it (pass that to port_unlock). */
static bool port_lock(uart_t *u) {
    int me = g_percpu_ready ? (int)this_cpu()->id : -2, free_ = -1;

    if (__atomic_load_n(&u->owner, __ATOMIC_ACQUIRE) == me) return false;
    while (!__atomic_compare_exchange_n(&u->owner, &free_, me, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
        free_ = -1;
        asm volatile("pause" ::: "memory");
    }
    return true;
}

static void port_unlock(uart_t *u, bool taken) {
    if (taken) __atomic_store_n(&u->owner, -1, __ATOMIC_RELEASE);
}

static inline uart_t *uart_get(int port) {
    return (port == SERIAL_COM1 || port == SERIAL_COM2) ? &g_uart[port] : NULL;
}

uint32_t serial_port_rx_seq(int port) {
    uart_t *u = uart_get(port);
    return u ? __atomic_load_n(&u->rx_wait.gen, __ATOMIC_RELAXED) : 0;
}

static inline uint32_t ring_count(uint32_t head, uint32_t tail) { return head - tail; }

void serial_init(int port) {
    uart_t *u = uart_get(port);
    if (!u) return;

    outb(u->base + UART_SCR, 0xAA);
    u->present = inb(u->base + UART_SCR) == 0xAA;
    if (!u->present) return;

    outb(u->base + UART_IER, 0x00);
    outb(u->base + UART_LCR, 0x80);            /* DLAB on */
    outb(u->base + UART_THR, 1);               /* divisor 1 = 115200 baud */
    outb(u->base + 1,        0);
    outb(u->base + UART_LCR, 0x03);            /* 8N1, DLAB off */
    outb(u->base + UART_FCR, 0xC7);            /* FIFO on, clear, 14-byte trigger */
    outb(u->base + UART_MCR, 0x0B);            /* DTR, RTS, OUT2 (gates the IRQ line) */
    (void)inb(u->base + UART_LSR);
    (void)inb(u->base + UART_MSR);
    (void)inb(u->base + UART_THR);
}

/* ---- TX/RX rings; callers run with IRQs off and hold the port lock ---- */

/** Moves queued bytes into an empty TX FIFO. Switches the THRE interrupt on/off. */
static void tx_pump(uart_t *u) {
    if (inb(u->base + UART_LSR) & LSR_THRE) {
        for (int i = 0; i < UART_FIFO_DEPTH && u->tx_head != u->tx_tail; i++) {
            outb(u->base + UART_THR, u->tx[u->tx_tail++ & (RING_SIZE - 1)]);
        }
    }
    if (u->irq_mode) {
        uint8_t ier = (u->rx_stalled ? 0 : IER_RX) | IER_STATUS | (u->tx_head != u->tx_tail ? IER_TX : 0);
        outb(u->base + UART_IER, ier);
    }
}

/* Moves received bytes into the ring. A full ring stops the draining and the RX interrupt (see
 * serial_port_read), so a fast sender is slowed down by the UART's own flow control instead of losing data. */
static void rx_drain(uart_t *u) {
    while (inb(u->base + UART_LSR) & LSR_DR) {
        if (ring_count(u->rx_head, u->rx_tail) == RX_RING_SIZE) {
            u->rx_stalled = true;
            return;
        }
        u->rx[u->rx_head++ & (RX_RING_SIZE - 1)] = inb(u->base + UART_THR);
    }
}

static void uart_irq(isr_frame_t *frame) {
    uart_t *u = (frame->int_no == IRQ4_VECTOR) ? &g_uart[SERIAL_COM1] : &g_uart[SERIAL_COM2];
    pic_send_eoi(u->irq);

    bool taken = port_lock(u);
    while (!(inb(u->base + UART_IIR) & IIR_NONE)) {
        rx_drain(u);
        (void)inb(u->base + UART_LSR);
        tx_pump(u);
    }
    port_unlock(u, taken);
    drv_wake_all(&u->rx_wait);
}

static void uart_start_irq(uart_t *u) {
    if (__atomic_load_n(&u->irq_mode, __ATOMIC_ACQUIRE)) return;
    uintptr_t flags = local_irq_save();
    bool taken = port_lock(u);
    if (!u->irq_mode) {
        register_int_handler(IRQ0_VECTOR + u->irq, uart_irq, NULL);
        pic_unmask(u->irq);
        rx_drain(u);
        outb(u->base + UART_IER, IER_RX | IER_STATUS);
        __atomic_store_n(&u->irq_mode, true, __ATOMIC_RELEASE);
    }
    port_unlock(u, taken);
    local_irq_restore(flags);
}

/* ---- Port API -------------------------------------------------------- */

size_t serial_port_write(int port, const void *buf, size_t len) {
    uart_t *u = uart_get(port);
    if (!u || !u->present || !buf) return 0;
    uart_start_irq(u);

    const uint8_t *p = buf;
    uintptr_t flags = local_irq_save();
    bool taken = port_lock(u);
    size_t n = 0;
    while (n < len && ring_count(u->tx_head, u->tx_tail) < RING_SIZE) {
        u->tx[u->tx_head++ & (RING_SIZE - 1)] = p[n++];
    }
    tx_pump(u);
    port_unlock(u, taken);
    local_irq_restore(flags);
    return n;
}

size_t serial_port_read(int port, void *buf, size_t len) {
    uart_t *u = uart_get(port);
    if (!u || !u->present || !buf || !len) return 0;
    uart_start_irq(u);

    uint8_t *p = buf;
    uintptr_t flags = local_irq_save();
    while (u->rx_head == u->rx_tail) {
        if (drv_wait(&u->rx_wait)) {
            local_irq_restore(flags);
            return 0;                   /* interrupted: the caller sees a short read */
        }
    }
    size_t n = 0;
    bool taken = port_lock(u);
    while (n < len && u->rx_head != u->rx_tail) {
        p[n++] = u->rx[u->rx_tail++ & (RX_RING_SIZE - 1)];
    }
    if (u->rx_stalled) {
        u->rx_stalled = false;
        rx_drain(u);
        tx_pump(u);                         /* re-enables the RX interrupt */
    }
    port_unlock(u, taken);
    local_irq_restore(flags);
    return n;
}

size_t serial_port_rx_available(int port) {
    uart_t *u = uart_get(port);
    if (!u || !u->present) return 0;
    uart_start_irq(u);                  /* poll(2) on an idle port must see its interrupts */
    return ring_count(u->rx_head, u->rx_tail);
}

/* ---- Kernel log on COM1 (synchronous) -------------------------------- */

/** Sends len bytes, waiting for the FIFO as needed, without holding IRQs off while waiting. */
static void log_send(const char *s, size_t len) {
    uart_t *u = &g_uart[SERIAL_COM1];
    size_t i = 0;
    while (i < len) {
        uintptr_t flags = local_irq_save();
        bool taken = port_lock(u);
        if (u->tx_head != u->tx_tail) {
            tx_pump(u); /* keep order with data queued through the port API */
        } else if (inb(u->base + UART_LSR) & LSR_THRE) {
            for (int k = 0; k < UART_FIFO_DEPTH && i < len; k++) {
                outb(u->base + UART_THR, (uint8_t)s[i++]);
            }
        }
        port_unlock(u, taken);
        local_irq_restore(flags);
        if (i < len) asm volatile("pause");
    }
}

void serial_write(const char *str) {
    const char *run = str;
    for (const char *p = str; ; p++) {
        if (*p == '\n' || *p == '\0') {
            log_send(run, (size_t)(p - run));
            if (*p == '\0') return;
            log_send("\r\n", 2);
            run = p + 1;
        }
    }
}

/* ---- Power-off and reboot -------------------------------------------- */

void serial_hold_irqs(bool hold) {
    for (int port = SERIAL_COM1; port <= SERIAL_COM2; port++) {
        uart_t *u = &g_uart[port];
        if (!u->present) continue;
        uart_start_irq(u);              /* the port API's first use unmasks the line: that must not undo the hold */
        uintptr_t flags = local_irq_save();
        if (hold) pic_mask(u->irq);
        else pic_unmask(u->irq);
        local_irq_restore(flags);
    }
}

/* write() on a port returns once the bytes are in the TX ring; the interrupt handler sends the rest later, on the boot
 * CPU. A power-off from another CPU can come first: init's result line ("@@COALTEST exit=...") arrived cut after one
 * FIFO load. So the bytes accepted so far are sent here, by polling, before the machine is switched off. Bounded, so a
 * UART that never empties cannot keep the machine on. */
void serial_flush(void) {
    for (int port = SERIAL_COM1; port <= SERIAL_COM2; port++) {
        uart_t *u = &g_uart[port];
        if (!u->present) continue;
        uintptr_t flags = local_irq_save();
        bool taken = port_lock(u);
        uint64_t end = clock_monotonic_ns() + FLUSH_MAX_NS;
        while (clock_monotonic_ns() < end) {
            uint8_t lsr = inb(u->base + UART_LSR);
            if (u->tx_head == u->tx_tail && (lsr & LSR_TEMT)) break;
            if ((lsr & LSR_THRE) && u->tx_head != u->tx_tail) tx_pump(u);
            else asm volatile("pause");
        }
        port_unlock(u, taken);
        local_irq_restore(flags);
    }
}
