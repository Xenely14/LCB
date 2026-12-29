#ifdef PE32_PROVIDER
unsigned __stdcall GetCurrentThreadId(void);

__declspec(dllexport) unsigned plugin_data = 7;
__declspec(dllexport) unsigned _plugin_data = 11;
__declspec(dllexport) unsigned __stdcall plugin_sum(unsigned value) { return value + plugin_data; }
__declspec(dllexport) unsigned __fastcall plugin_diff(unsigned value) { return value - _plugin_data; }
static unsigned transform(unsigned value) { return value * 5 + plugin_data; }
static unsigned (*volatile invoke)(unsigned) = transform;

__declspec(dllexport) unsigned plugin_call(unsigned value) {
    return GetCurrentThreadId() ? invoke(value) : 0;
}
#else
__declspec(dllimport) void __stdcall ExitProcess(unsigned);

#ifdef PE32_CLIENT
__declspec(dllimport) unsigned plugin_data;
__declspec(dllimport) unsigned _plugin_data;
__declspec(dllimport) unsigned __stdcall plugin_sum(unsigned);
__declspec(dllimport) unsigned __fastcall plugin_diff(unsigned);
__declspec(dllimport) unsigned plugin_call(unsigned);

void start(void) {
    if (plugin_data != 7 || _plugin_data != 11) ExitProcess(1);
    if (plugin_sum(35) != 42 || plugin_diff(53) != 42) ExitProcess(2);
    ExitProcess(plugin_call(7) == 42 ? 0 : 3);
}
#endif

#ifdef PE32_REBASE
typedef void *Handle;
typedef unsigned (*PluginCall)(unsigned);

__declspec(dllimport) Handle __stdcall VirtualAlloc(Handle, unsigned, unsigned, unsigned);
__declspec(dllimport) Handle __stdcall LoadLibraryA(const char *);
__declspec(dllimport) void *__stdcall GetProcAddress(Handle, const char *);

void start(void) {
    Handle preferred = (Handle)0x10000000;
    Handle dll;
    PluginCall call;
    unsigned *data;
    VirtualAlloc(preferred, 4096, 0x2000, 1);
    dll = LoadLibraryA(".\\build\\win32_builtin.dll");
    if (!dll || dll == preferred) ExitProcess(2);
    call = (PluginCall)GetProcAddress(dll, "plugin_call");
    data = GetProcAddress(dll, "plugin_data");
    ExitProcess(data && *data == 7 && call && call(7) == 42 ? 0 : 3);
}
#endif
#endif
