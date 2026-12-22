#include "ulib.h"

int main(int argc, char **argv) {
    for (int i = 1; i < argc; i++) {
        if (i > 1) {
            uputs(" ");
        }
        uputs(argv[i]);
    }
    uputs("\n");
    return 0;
}
