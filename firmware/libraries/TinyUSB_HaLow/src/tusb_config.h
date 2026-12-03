// TinyUSB configuration for HaLowRouter's USB networking (CDC-ACM console + CDC-NCM).
// ESP32-S3 OTG controller, device role, full speed, FreeRTOS, DWC2 slave (non-DMA) mode.
#pragma once

#define CFG_TUSB_MCU               OPT_MCU_ESP32S3
#define CFG_TUSB_OS                OPT_OS_FREERTOS
#define CFG_TUSB_DEBUG             0

#define CFG_TUD_ENABLED            1
#define CFG_TUH_ENABLED            0
#define CFG_TUD_MAX_SPEED          OPT_MODE_FULL_SPEED
#define CFG_TUD_ENDPOINT0_SIZE     64
#define CFG_TUD_DWC2_DMA_ENABLE    0
#define CFG_TUD_DWC2_SLAVE_ENABLE  1

// usbd event queue: bus events, transfer completions and our wake-up calls
#define CFG_TUD_TASK_QUEUE_SZ      32

// Classes: one CDC-ACM (console) and one CDC-NCM (network). No ECM/RNDIS, no vendor class
// (the MS OS 2.0 vendor request is answered from tud_vendor_control_xfer_cb).
#define CFG_TUD_CDC                1
#define CFG_TUD_NCM                1
#define CFG_TUD_ECM_RNDIS          0
#define CFG_TUD_VENDOR             0
#define CFG_TUD_MSC                0
#define CFG_TUD_HID                0
#define CFG_TUD_MIDI               0

#define CFG_TUD_CDC_EP_BUFSIZE     64
#define CFG_TUD_CDC_RX_BUFSIZE     1024
#define CFG_TUD_CDC_TX_BUFSIZE     1024

#define CFG_TUD_NET_MTU                 1514
#define CFG_TUD_NCM_IN_NTB_MAX_SIZE     3200
#define CFG_TUD_NCM_OUT_NTB_MAX_SIZE    3200
#define CFG_TUD_NCM_IN_NTB_N            2
#define CFG_TUD_NCM_OUT_NTB_N           2
