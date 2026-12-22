/**
 * @file virtio_console.h
 * @brief What a program can ask of /dev/hvcN and /dev/vportNp1.
 */
#ifndef VIRTIO_CONSOLE_H
#define VIRTIO_CONSOLE_H

/** ioctl(fd, HVC_IOC_RCVLOWAT, n): poll() reports input when n bytes wait (like SO_RCVLOWAT; 1 at first, at most half of
 *  what the receive buffers hold). It holds until the next call or until a read() that has to wait. A reader that asks
 *  for more than will come must use a timeout, and ask for 1 again when it expires. */
#define HVC_IOC_RCVLOWAT 0x4801u

#endif
