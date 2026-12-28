/* SPDX-License-Identifier: Apache-2.0 */
#include <cstdio>

int xsai_pusch_rx_replay_main(int argc, char **argv);
int xsai_pdsch_check_main(int argc, char **argv);
int xsai_control_replay_main(int argc, char **argv);

int main(int argc, char **argv)
{
    if (argc != 9) {
        std::fprintf(stderr, "Usage: %s RX_ASSETS CAPTURE SLOT TX_TABLES TX_FIXTURES CONTROL_TRACE POLAR_TRACE RESULT\n", argv[0]);
        return 2;
    }
    char decode[] = "--xsai-decode-iq";
    char *rx[]{argv[0], decode, argv[1], argv[2], argv[3], argv[8]};
    char *tx[]{argv[0], argv[4], argv[5]};
    char *control[]{argv[0], argv[6]};
    char *polar[]{argv[0], argv[7]};
    if (xsai_pusch_rx_replay_main(6, rx) || xsai_pdsch_check_main(3, tx)
        || xsai_control_replay_main(2, control) || xsai_control_replay_main(2, polar)
        || xsai_pusch_rx_replay_main(6, rx))
        return 1;
    std::puts("XSAI_L1_LINKED_REPLAY_PASS");
}
