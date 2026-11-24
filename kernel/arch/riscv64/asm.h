#pragma once

#define RV_TF_PC     256
#define RV_TF_STATUS 264
#define RV_TF_CAUSE  272
#define RV_TF_TVAL   280
#define RV_TF_SIZE   288

#define RV_CTX_SP    8
#define RV_CTX_S     16
#define RV_FP_FCSR   256

#define RV_SSTATUS_SIE  (1 << 1)
#define RV_SSTATUS_SPIE (1 << 5)
#define RV_SSTATUS_SPP  (1 << 8)
#define RV_SSTATUS_FS   (3 << 13)
