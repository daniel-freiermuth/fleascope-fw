// *** flash.c ********************************************************
// this file implements the low level flash control and access, as well
// as the "s19 upgrade" or "hex upgrade" functionality for upgrading
// firmware.

#include "main.h"

#define NVMDATA  NVMDATA0

#define NVMOP_PAGE_ERASE        0x4      // Page erase operation
#define NVMOP_WORD_PGM          0x1      // Word program operation
#define NVMOP_QWORD_PGM         0x2      // Quad Word program operation

#undef NVMCON_WR
#define NVMCON_WR  _NVMCON_WR_MASK

// NVM unlock: same key sequence as SYSKEY_UNLOCK(). A macro, not a function,
// because flash_upgrade_ram() runs from RAM while flash is erased.
#define NVMKEY_UNLOCK()  do { NVMKEY = 0; NVMKEY = UNLOCK_KEY1; NVMKEY = UNLOCK_KEY2; } while (0)

    // NVMOP can be written only when WREN is zero. So, clear WREN.
    /* Clear and Set, as NVMCON contains status bits and hence need to be accessed atomically.
     * Using bit field access may erroneously cause status bits to get cleared */
    // Set WREN to enable writes to the WR bit and to prevent NVMOP modification
    // Write the unlock key sequence
    // Start the operation
    // Wait for WR bit to clear
        // NULL
    // assert no errors
#define FLASH_OPERATION(nvmop) \
    NVMCONCLR = _NVMCON_WREN_MASK; \
    NVMCONCLR = _NVMCON_NVMOP_MASK; \
    NVMCONSET = ( _NVMCON_NVMOP_MASK & (((uint32_t)(nvmop)) << _NVMCON_NVMOP_POSITION) ); \
    NVMCONSET = _NVMCON_WREN_MASK; \
    NVMKEY_UNLOCK(); \
    NVMCONSET = _NVMCON_WR_MASK; \
    while (NVMCON & NVMCON_WR) { \
    } \
    assert_ram(! (NVMCON & NVMCON_WR)); \
    assert_ram(! (NVMCON & (_NVMCON_WRERR_MASK | _NVMCON_LVDERR_MASK)))

// Statement macros for flash_upgrade_ram(), which runs from RAM while program
// flash is erased and so must not call flash-resident code such as
// flash_erase_pages(). They use its static addr, data, nwords, npages and
// (SODEBUG) i.
#define FLASH_ERASE_PAGES_RAM(start, n) \
    do { \
        addr = (uint32 *)(start); \
        npages = (n); \
        while (npages) { \
            NVMADDR = KVA_TO_PA((unsigned int)addr); \
            FLASH_OPERATION(NVMOP_PAGE_ERASE); \
            npages--; \
            addr += FLASH_PAGE_SIZE/sizeof(uint32); \
        } \
    } while (0)

// erase, then in SODEBUG builds check every word of the region reads back erased
#if SODEBUG
#define FLASH_ERASE_VERIFY_PAGES_RAM(start, n) \
    do { \
        FLASH_ERASE_PAGES_RAM(start, n); \
        addr = (uint32 *)(start); \
        npages = (n); \
        for (i = 0; i < npages*FLASH_PAGE_SIZE/sizeof(uint32); i++) { \
            assert_ram(addr[i] == 0xFFFFFFFF); \
        } \
    } while (0)
#else
#define FLASH_ERASE_VERIFY_PAGES_RAM(start, n)  FLASH_ERASE_PAGES_RAM(start, n)
#endif

// in SODEBUG builds check the n words at dst read back as the n words at src
#if SODEBUG
#define VERIFY_WORDS_RAM(dst, src, n) \
    do { \
        addr = (uint32 *)(dst); \
        data = (uint32 *)(src); \
        nwords = (n); \
        for (i = 0; i < nwords; i++) { \
            assert_ram(addr[i] == data[i]); \
        } \
    } while (0)
#else
#define VERIFY_WORDS_RAM(dst, src, n)  do { } while (0)
#endif

// program n words from src to dst one word at a time, then verify them
#define FLASH_WRITE_VERIFY_WORDS_RAM(dst, src, n) \
    do { \
        addr = (uint32 *)(dst); \
        data = (uint32 *)(src); \
        nwords = (n); \
        while (nwords) { \
            NVMADDR = KVA_TO_PA((unsigned int)addr); \
            NVMDATA = *data; \
            FLASH_OPERATION(NVMOP_WORD_PGM); \
            nwords--; \
            addr++; \
            data++; \
        } \
        VERIFY_WORDS_RAM(dst, src, n); \
    } while (0)

// program n words from src to dst a quad word at a time, then verify them.
// Note: Use only Quad Word program operation (NVMOP<3:0> = 0010) when
// programming data into the sequence and configuration spaces.
#define FLASH_WRITE_VERIFY_QWORDS_RAM(dst, src, n) \
    do { \
        addr = (uint32 *)(dst); \
        data = (uint32 *)(src); \
        nwords = (n); \
        while (nwords) { \
            assert_ram((nwords & 3) == 0); \
            NVMADDR = KVA_TO_PA((unsigned int)addr); \
            NVMDATA0 = *data++; \
            addr++; \
            nwords--; \
            NVMDATA1 = *data++; \
            addr++; \
            nwords--; \
            NVMDATA2 = *data++; \
            addr++; \
            nwords--; \
            NVMDATA3 = *data++; \
            addr++; \
            nwords--; \
            FLASH_OPERATION(NVMOP_QWORD_PGM); \
        } \
        VERIFY_WORDS_RAM(dst, src, n); \
    } while (0)

static
void
__attribute__((nomips16))
flash_operation(unsigned int nvmop)
{
    FLASH_OPERATION(nvmop);
}

// raise to IPL7 and suspend DMA, spinning until the suspend takes effect;
// DMA bus masters must be quiesced before any NVM operation. Returns the
// previous IPL for flash_resume_dma(). Flash-resident: NEVER call from
// flash_upgrade_ram().
static int
flash_suspend_dma(void)
{
    int x;

    x = splx(7);

    DMACONSET = _DMACON_SUSPEND_MASK;
    while (! DMACONbits.SUSPEND) {
        // NULL
    }

    return x;
}

// resume DMA and restore the IPL returned by flash_suspend_dma()
static void
flash_resume_dma(int x)
{
    DMACONCLR = _DMACON_SUSPEND_MASK;

    (void)splx(x);
}

void
flash_erase_pages(uint32 *addr_in, uint32 npages_in)
{
#if SODEBUG
    uint32 i;
#endif
    int x;
    uint32 *addr;
    uint32 npages;

    addr = addr_in;
    npages = npages_in;

    x = flash_suspend_dma();

    // while there are more pages to erase...
    while (npages) {
        // Convert Address to Physical Address
        NVMADDR = KVA_TO_PA((unsigned int)addr);

        // Unlock and Erase Page
        flash_operation(NVMOP_PAGE_ERASE);

        npages--;
        addr += FLASH_PAGE_SIZE/sizeof(uint32);
    }

    flash_resume_dma(x);

#if SODEBUG
    for (i = 0; i < npages_in*FLASH_PAGE_SIZE/sizeof(uint32); i++) {
        assert(addr_in[i] == 0xFFFFFFFF);
    }
#endif
}

void
flash_write_words(uint32 *addr_in, const uint32 *data_in, uint32 nwords_in)
{
#if SODEBUG
    uint32 i;
#endif
    int x;
    uint32 *addr;
    const uint32 *data;
    uint32 nwords;

    addr = addr_in;
    data = data_in;
    nwords = nwords_in;

    x = flash_suspend_dma();

    while (nwords--) {
        // Convert Address to Physical Address
        NVMADDR = KVA_TO_PA((unsigned int)addr);

        // Load data into NVMDATA register
        NVMDATA = *data;

        // Unlock and Write Word
        flash_operation(NVMOP_WORD_PGM);

        addr++;
        data++;
    }

    flash_resume_dma(x);

#if SODEBUG
    for (i = 0; i < nwords_in; i++) {
        assert(addr_in[i] == data_in[i]);
    }
#endif
}

// this function performs the final step of a firmware flash upgrade.
void
__longramfunc__
__attribute__((nomips16, noreturn))
flash_upgrade_ram(void)
{
#if SODEBUG
    // a failed assert_ram() halts for the debugger: addr[i] is the word that
    // did not erase or verify, data[i] the staged word it was written from
    static uint32 i;
#endif
    static uint32 *addr;
    static const uint32 *data;
    static uint32 nwords;
    static uint32 npages;

    // N.B. this code generates no relocations so we can run it from RAM!!!
    // un write protect boot memory
    NVMKEY_UNLOCK();
    NVMBWPCLR = 0x1f1f;

    // erase the program flash
    // flash_erase_pages()
    FLASH_ERASE_VERIFY_PAGES_RAM(FLASH_START, FLASH_BYTES/2/FLASH_PAGE_SIZE);

    // and re-flash the program flash from the staging area
    // flash_write_words()
    FLASH_WRITE_VERIFY_WORDS_RAM(FLASH_START, FLASH_START+FLASH_BYTES/2,
                                 (FLASH_BYTES/2 - FLASH2_BYTES)/sizeof(uint32));

    // erase the boot flash (no erased-check: it is disabled for boot flash)
    // flash_erase_pages()
    FLASH_ERASE_PAGES_RAM(FLASH2_START, FLASH2_BYTES/FLASH_PAGE_SIZE);

    // and re-flash the boot flash from the staging area
    // flash_write_words()
    FLASH_WRITE_VERIFY_QWORDS_RAM(FLASH2_START, FLASH_START+FLASH_BYTES-FLASH2_BYTES,
                                  FLASH2_BYTES/sizeof(uint32));

    // erase the staging area
    // flash_erase_pages(FLASH_BYTES/2, FLASH_BYTES/2/FLASH_PAGE_SIZE)
    FLASH_ERASE_VERIFY_PAGES_RAM(FLASH_START+FLASH_BYTES/2, FLASH_BYTES/2/FLASH_PAGE_SIZE);

    // reset the MCU
    SOFTWARE_RESET();
}

static int
gethex(const char *p)
{
    char c;

    c = *p;
    if (c >= '0' && c <= '9') {
        return c - '0';
    } else if (c >= 'A' && c <= 'F') {
        return 10 + c - 'A';
    } else if (c >= 'a' && c <= 'f') {
        return 10 + c - 'a';
    } else {
        return -1;
    }
}

static int
get2hex(char **p)
{
    int v1, v0;

    v1 = gethex(*p);
    if (v1 == -1) {
        return -1;
    }
    v0 = gethex(*p+1);
    if (v0 == -1) {
        return -1;
    }

    (*p) += 2;
    return v1*16+v0;
}

// read count bytes of hex from *hex into *value, big-endian or little-endian,
// adding each byte to the record checksum *sum; on bad hex, print
// "bad <what>" and return false.
static bool
get_hex_bytes(char **hex, int count, bool little_endian, int *sum, uint32 *value, const char *what)
{
    int i;
    int n;

    *value = 0;
    for (i = 0; i < count; i++) {
        n = get2hex(hex);
        if (n == -1) {
            printf("\nbad %s\n", what);
            return false;
        }
        *sum += n;
        if (little_endian) {
            *value |= (uint32)n<<(8*i);
        } else {
            *value = *value*256+(uint32)n;
        }
    }
    return true;
}

// this function downloads a new HEX firmware file to a staging
// area, and then installs it by calling a RAM copy of flash_upgrade_ram().
void
flash_upgrade(void)
{
    int y;
    int sum;
    uint32 addr;
    uint32 paddr;
    uint32 vaddr;
    uint32 taddr;
    uint32 type;
    uint32 count;
    uint32 extend;
    uint32 checksum;
    char *hex;
    bool done;
    bool error;
    uint32 data;
    bool begun;

    if ((uintptr)end_of_static > FLASH_START+FLASH_BYTES/2-FLASH2_BYTES) {
        printf("code exceeds half of flash\n");
        return;
    }

    // erase the staging area
    flash_erase_pages((uint32 *)(FLASH_START+FLASH_BYTES/2), FLASH_BYTES/2/FLASH_PAGE_SIZE);

    printf("paste HEX upgrade file now...\n");
    terminal_echo = false;

    y = 0;
    done = false;
    error = false;
    begun = false;
    extend = 0;  // Intel HEX: upper address bits are 0 until a :04 record

    do {
        // wait for an hex command line
        if (main_command) {
            main_command = NULL;
            terminal_command_ack(false);
        }

        while (! main_command) {
            terminal_poll();
        }

        hex = main_command;
        while (isspace(*hex)) {
            hex++;
        }

        if (! *hex) {
            continue;
        }

        sum = 0;

        // parse hex header
        if (*hex++ != ':') {
            printf("\nbad record\n");
            break;
        }

        // 1 byte of count
        if (! get_hex_bytes(&hex, 1, false, &sum, &count, "count")) {
            break;
        }

        // 2 bytes of address
        if (! get_hex_bytes(&hex, 2, false, &sum, &addr, "address")) {
            break;
        }
        addr = extend<<16 | addr;
        paddr = KVA_TO_PA(addr);
        vaddr = (uint32)PA_TO_KVA1(paddr);

        // 1 byte of record type
        if (! get_hex_bytes(&hex, 1, false, &sum, &type, "type")) {
            break;
        }

        if (type == 1 && count == 0) {
            // eof
            done = true;
        } else if (type == 4 && count == 2) {
            // get the extended address
            if (! get_hex_bytes(&hex, 2, false, &sum, &extend, "address")) {
                break;
            }
            begun = true;
        } else if (type == 0) {
            // we flash 4 bytes at a time!
            if (count % 4) {
                printf("\nbad count\n");
                break;
            }

            // while there is more data
            while (count) {
                assert(count % 4 == 0);

                // get 4 bytes of data
                if (! get_hex_bytes(&hex, 4, true, &sum, &data, "data")) {
                    break;
                }

                taddr = 0;
                if (paddr >= KVA_TO_PA(FLASH_START) && paddr < KVA_TO_PA(FLASH_START)+FLASH_BYTES/2-FLASH2_BYTES) {
                    // program data goes in the second half of flash (the staging area)
                    taddr = vaddr + FLASH_BYTES/2;
                } else if (paddr >= KVA_TO_PA(FLASH2_START) && paddr < KVA_TO_PA(FLASH2_START)+FLASH2_BYTES) {
                    // this is bootflash data; program the words in the last FLASH2_BYTES of the staging area
                    taddr = FLASH_START + FLASH_BYTES - FLASH2_BYTES + (vaddr - FLASH2_START);
                } else if (! error) {
                    printf("\nbad address 0x%x\n", paddr);
                    error = true;
                }

                if (taddr) {
                    if (*(uint32 *)taddr == 0xFFFFFFFF) {
                        // program the words
                        flash_write_words((uint32 *)taddr, &data, 1);
                    } else if (! error) {
                        printf("\nduplicate address 0x%x\n", paddr);
                        error = true;
                    }
                }

                addr += 4;
                vaddr += 4;
                paddr += 4;
                assert(count >= 4);
                count -= 4;
            }
            if (count) {
                break;
            }
        } else {
            printf("\nbad record\n");
            break;
        }

        // verify 1 byte of checksum
        if (! get_hex_bytes(&hex, 1, false, &sum, &checksum, "checksum")) {
            break;
        }
        if ((sum & 0xff) != 0x00) {
            printf("\nbad checksum 0x%x\n", (uint)(sum & 0xff));
            break;
        }

        if (++y%4 == 0) {
            printf(".");
        }
    } while (! done);

    if (! begun || ! done || error) {
        if (main_command) {
            main_command = NULL;
            terminal_command_ack(false);
        }

        // we're in trouble!
        if (! begun) {
            printf(":04 record not found\n");
        }
        if (! done) {
            printf(":01 record not found\n");
        }
        printf("upgrade failed\n");
        terminal_echo = true;
        return;
    }

    // we're committed to upgrade!
    printf("\npaste done!\n");

    printf("programming flash for upgrade...\n");
    printf("wait for heartbeat LED to blink!\n");
    delay(100);

    // N.B. this is an incompatible upgrade; if we crash before we are through,
    // we might be in trouble.

    // disable interrupts and suspend DMA
    (void)flash_suspend_dma();

    delay(100);

    // N.B. the flash upgrade routine is already copied to RAM
    // run it!
    flash_upgrade_ram();

    // we should not come back!
    ASSERT(0);  // stop!
}
