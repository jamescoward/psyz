#ifndef PSYZ_GTE_TABLES_H
#define PSYZ_GTE_TABLES_H

// rcossin_tbl, the GTE divider's UNR table, SQRT and s_rsqrt_table of the
// SDK's libgte, made by Psyz_GteMakeTables (gte_tables.c).
extern short psyz_rcossin_tbl[4096][2];
extern unsigned char psyz_unr_table[257];
extern short SQRT[192];
extern short s_rsqrt_table[198];
extern volatile int psyz_gte_tables_ready;

void Psyz_GteMakeTables(void);

#define GTE_TABLES()                                                           \
    do {                                                                       \
        if (!psyz_gte_tables_ready)                                            \
            Psyz_GteMakeTables();                                              \
    } while (0)

#endif
