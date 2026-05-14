/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * adc_chardev.h — shared kernel/userspace definitions for adc_chardev
 *
 * Include from both the kernel module and userspace test programs.
 * UAPI-style: only standard C types, no kernel-internal headers.
 *
 * Author: Dev Aryan <devaryan7766@gmail.com>
 */

#ifndef _ADC_CHARDEV_H
#define _ADC_CHARDEV_H

#ifdef __KERNEL__
#include <linux/ioctl.h>
#include <linux/types.h>
#else
#include <sys/ioctl.h>
#include <stdint.h>
typedef uint32_t __u32;
#endif

struct adc_config {
	__u32 sample_rate;   /* Hz: 1–100000               */
	__u32 resolution;    /* bits: 8, 10, 12, or 16     */
	__u32 channel;       /* ADC channel select: 0–7    */
};

#define ADC_IOC_MAGIC       'A'

#define ADC_IOCTL_GET_CONFIG  _IOR(ADC_IOC_MAGIC, 1, struct adc_config)
#define ADC_IOCTL_SET_CONFIG  _IOW(ADC_IOC_MAGIC, 2, struct adc_config)
#define ADC_IOCTL_FLUSH       _IO(ADC_IOC_MAGIC,  3)

/* Samples are always u16 in the FIFO regardless of resolution.
 * Values are right-justified: a 12-bit sample occupies bits [11:0].
 */
#define ADC_SAMPLE_SIZE  sizeof(uint16_t)

/* voltage_mV = (sample / ((1 << resolution) - 1)) * vref_mV */

#endif
