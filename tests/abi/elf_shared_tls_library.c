/* A C library with more TLS than a late load can reserve using Initial Exec. */
_Thread_local int tls_initialized = 43;
static _Alignas(16) _Thread_local int tls_zero[8192];
extern _Thread_local int foreign_tls;
static int local_value = 19;
extern int foreign_value;
static _Thread_local int *local_pointer = &local_value;
static _Thread_local int *foreign_pointer = &foreign_value;

int *initialized_address(void) { return &tls_initialized; }
int *zero_address(void) { return tls_zero; }
int *foreign_address(void) { return &foreign_tls; }
int **local_pointer_address(void) { return &local_pointer; }
int **foreign_pointer_address(void) { return &foreign_pointer; }
