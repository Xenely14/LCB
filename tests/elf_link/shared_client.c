extern _Thread_local int library_tls, library_zero;
int step_library(void);

int main(void) {
    return library_tls != 23 || library_zero != 0 || step_library() != 38 || library_tls != 24;
}
