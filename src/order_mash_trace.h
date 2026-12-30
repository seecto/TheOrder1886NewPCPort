/* Button-mash prompts, detected from the game itself: a breakpoint on its mash-meter update,
 * which runs only while a prompt is up. The handler does the replaced instruction's work and
 * notes the time; the pad reads it (mash assist). Nothing is logged while playing. */
#ifndef ORDER_MASH_TRACE_H
#define ORDER_MASH_TRACE_H
#ifdef _WIN32
#define MASH_UPDATE 0xb106c2u /* mov rax,[r13+0x58]: once a frame while a meter is live */
static unsigned char *mash_image;

static LONG WINAPI mash_breakpoint(EXCEPTION_POINTERS *info) {
    if (info->ExceptionRecord->ExceptionCode != EXCEPTION_BREAKPOINT ||
        (const unsigned char *)info->ExceptionRecord->ExceptionAddress != mash_image + MASH_UPDATE)
        return EXCEPTION_CONTINUE_SEARCH;
    CONTEXT *c = info->ContextRecord;
    runtime_mash_seen = GetTickCount64();
    memcpy(&c->Rax, (const unsigned char *)c->R13 + 0x58, 8);
    c->Rip = (DWORD64)(uintptr_t)mash_image + MASH_UPDATE + 4;
    return EXCEPTION_CONTINUE_EXECUTION;
}

/* Call while the image is still writable. Another build of the game is left alone. */
static void mash_trace_install(unsigned char *image, uint64_t size) {
    static const unsigned char update[] = {0x49, 0x8b, 0x45, 0x58, 0xc4, 0xe1, 0xfa, 0x2a, 0x80, 0x98, 0x01, 0, 0};
    if (size < MASH_UPDATE + sizeof(update) || memcmp(image + MASH_UPDATE, update, sizeof(update))) {
        puts("Mash assist: unavailable, this build of the game does not match");
        return;
    }
    mash_image = image;
    if (AddVectoredExceptionHandler(1, mash_breakpoint)) image[MASH_UPDATE] = 0xcc;
}
#endif
#endif
