#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <errno.h>
#include <netdb.h>
#include <stdbool.h>
#include <termios.h>  // NEW: Provides tcflush() and TCIFLUSH for clearing terminal input.
#include "network.h"
#include "constants.h"

#define BUFFER_SIZE 4096

/* ANSI terminal styles: no external color library is required. */
#define RESET   "\033[0m"
#define BOLD    "\033[1m"
#define BLUE    "\033[34m"
#define YELLOW  "\033[33m"
#define RED     "\033[31m"
#define PURPLE  "\033[35m"
#define GRAY    "\033[90m"
#define CYAN    "\033[36m"
#define MAGENTA "\033[35m"
#define GREEN   "\033[32m"
#define ORANGE  "\033[38;5;208m"
#define WHITE   "\033[37m"


static void discard_pending_terminal_input(void) {
    if (isatty(STDIN_FILENO)) {
        if (tcflush(STDIN_FILENO, TCIFLUSH) == -1 && errno != ENOTTY) {
            perror("tcflush");
        }
    }
}


static void print_server_message(const char *message) {
    if (strncmp(message, "START:", 6) == 0) {
        printf("%s%s%s\n", CYAN, message + 6, RESET);

    } else if (strncmp(message, "WAIT:", 5) == 0) {
        printf("%s%s%s\n", CYAN, message + 5, RESET);

    } else if (strncmp(message, "INVALID:", 8) == 0) {
        printf("%s%s%s\n", RED, message + 8, RESET);

    } else if (strncmp(message, "CAUTION:", 8) == 0) {
        printf("%s%s%s\n", ORANGE, message, RESET);

    } else if (strncmp(message, "ROUND_OVER:", 11) == 0) {
        const char *body = message + 11;
        const char *round_label = strstr(body, "Round ");
        const char *winner_label = strstr(body, "Player ");

        if (round_label == body) {
            const char *colon = strchr(round_label, ':');

            if (colon != NULL) {
                printf("%s%s%.*s%s%s%s\n",
                       MAGENTA, BOLD,
                       (int)(colon - round_label + 1),
                       round_label, RESET, MAGENTA, colon + 1);
            } else {
                printf("%s%s%s%s\n", MAGENTA, BOLD, body, RESET);
            }
        } else {
            printf("%s%s%s%s\n", MAGENTA, BOLD, body, RESET);
        }

        if (winner_label != NULL && strstr(winner_label, "wins") != NULL) {
            /* Highlight the winner separately. */
            const char *end = strchr(winner_label, '.');

            if (end == NULL)
                end = winner_label + strlen(winner_label);

            printf("%s%s%.*s%s\n",
                   GREEN, BOLD,
                   (int)(end - winner_label),
                   winner_label, RESET);
        }

    } else if (strncmp(message, "MATCH_RESULT:", 13) == 0) {
        printf("%s%s%s%s\n", GREEN, BOLD, message + 13, RESET);

    } else if (strncmp(message, "CONNECTED:", 10) == 0) {
        printf("%s%s%s\n", MAGENTA, message + 10, RESET);

    } else if (strncmp(message, "STATE:", 6) == 0) {
        printf("%s%s%s\n", YELLOW, message + 6, RESET);

    } else if (strncmp(message, "Mystery Block:", 14) == 0) {
        printf("%s%s%s\n", PURPLE, message, RESET);

    } else if (strncmp(message, "OVER:", 5) == 0) {
        printf("%s%s%s\n", MAGENTA, message + 5, RESET);

    } else {
        printf("%s\n", message);
    }
}


#define MAX_NOTICES 4
#define NOTICE_SIZE 256

/* What the client remembers so it can redraw the whole screen. */
typedef struct {
    char cells[BOARD_SIZE][BOARD_SIZE]; /* board currently being received */
    int rows;                           /* board rows received so far */
    bool receiving_board;
    int cycle;
    int round, total_rounds, player;    /* taken from the START message */
    int points;                         /* from the latest STATE message */
    char free_ability[32];
    int pos_row, pos_col;
    bool board_ready;                   /* board received, waiting to draw */
    char round_result[NOTICE_SIZE];     /* last ROUND_OVER line */
    char notices[MAX_NOTICES][NOTICE_SIZE]; /* messages not yet redrawn */
    int notice_count;
} Screen;


static void clear_screen(void) {
    if (isatty(STDOUT_FILENO)) {
        printf("\033[H\033[2J");
    }
}


static void print_title_screen(void) {
    clear_screen();
    printf("\n%s%s", CYAN, BOLD);
    printf("  +---------------------------------------------+\n");
    printf("  |               G R I D L O C K               |\n");
    printf("  +---------------------------------------------+%s\n", RESET);
    printf("        Build walls. Trap your opponent.\n\n");
}


/* Every cell is three characters wide. Empty cells are blank inside the grid. */
static void print_cell(char cell) {
    switch (cell) {
        case CELL_P1:       printf("\033[1;97;44m 1 " RESET); break;
        case CELL_P2:       printf("\033[1;30;43m 2 " RESET); break;
        case CELL_P1_TRAIL: printf(BOLD BLUE " # " RESET); break;
        case CELL_P2_TRAIL: printf(BOLD YELLOW " # " RESET); break;
        case CELL_WALL:     printf(GRAY " # " RESET); break;
        case CELL_OBSTACLE: printf(BOLD RED " X " RESET); break;
        case CELL_MYSTERY:  printf(BOLD PURPLE " ? " RESET); break;
        case CELL_EMPTY:    printf("   "); break;
        default:            printf(" %c ", cell); break;
    }
}


#define PANEL_LINE "══════════════════════════"

/* One "label  value" line of the status panel. */
static void panel_value(const char *label, const char *color, const char *value) {
    printf(CYAN "║" RESET " %-8s%s%-16s" RESET " " CYAN "║" RESET, label, color, value);
}

static void panel_text(const char *text, const char *style) {
    printf(CYAN "║" RESET " %s%-24s" RESET " " CYAN "║" RESET, style, text);
}

static void panel_legend(char cell, const char *text) {
    printf(CYAN "║" RESET " ");
    print_cell(cell);
    printf(" %-20s " CYAN "║" RESET, text);
}


/* Prints line number `line` of the panel to the right of the board. */
static void print_panel(const Screen *s, int line) {
    char value[32];

    printf("   ");
    switch (line) {
        case 0:  printf(CYAN "╔" PANEL_LINE "╗" RESET); break;
        case 1:  panel_text("STATUS", BOLD CYAN); break;
        case 2:  snprintf(value, sizeof(value), "%d of %d", s->round, s->total_rounds);
                 panel_value("Round", "", value); break;
        case 3:  snprintf(value, sizeof(value), "%d", s->cycle);
                 panel_value("Cycle", "", value); break;
        case 4:  snprintf(value, sizeof(value), "%d / %d", s->points, MAX_POINTS);
                 panel_value("Points", BOLD GREEN, value); break;
        case 5:  panel_value("Free", BOLD PURPLE, s->free_ability); break;
        case 6:  snprintf(value, sizeof(value), "(%d,%d)", s->pos_row, s->pos_col);
                 panel_value("Pos", "", value); break;
        case 7:  printf(CYAN "╠" PANEL_LINE "╣" RESET); break;
        case 8:  panel_text("COMMANDS          cost", BOLD CYAN); break;
        case 9:  panel_text("0 W   move           0", ""); break;
        case 10: panel_text("1 D   sprint         2", ""); break;
        case 11: panel_text("2 A   jump           3", ""); break;
        case 12: panel_text("3     bomb           5", ""); break;
        case 13: panel_text("W/S = up/down", GRAY); break;
        case 14: panel_text("A/D = left/right", GRAY); break;
        case 15: printf(CYAN "╠" PANEL_LINE "╣" RESET); break;
        case 16: panel_text("LEGEND", BOLD CYAN); break;
        case 17: panel_legend(CELL_P1, s->player == 1 ? "Player 1 (you)" : "Player 1"); break;
        case 18: panel_legend(CELL_P2, s->player == 2 ? "Player 2 (you)" : "Player 2"); break;
        case 19: panel_legend(CELL_P1_TRAIL, "P1 wall"); break;
        case 20: panel_legend(CELL_P2_TRAIL, "P2 wall"); break;
        case 21: panel_legend(CELL_OBSTACLE, "Obstacle"); break;
        case 22: panel_legend(CELL_MYSTERY, "Mystery Block"); break;
        case 23: printf(CYAN "╚" PANEL_LINE "╝" RESET); break;
        default: break;
    }
}


/* A horizontal grid line: left, middle and right are box-drawing pieces. */
static void print_grid_line(const char *left, const char *middle, const char *right) {
    printf("    " GRAY "%s", left);
    for (int col = 0; col < BOARD_SIZE; col++) {
        printf("───%s", col < BOARD_SIZE - 1 ? middle : right);
    }
    printf(RESET);
}


static void print_server_message(const char *message);


static void draw_screen(Screen *screen) {
    int line = 0;

    clear_screen();

    printf(BOLD "GRIDLOCK" RESET "  |  Round %d of %d  |  Cycle %d",
           screen->round, screen->total_rounds, screen->cycle);
    if (screen->player == 1) printf("  |  You: " BOLD BLUE "Player 1" RESET);
    if (screen->player == 2) printf("  |  You: " BOLD YELLOW "Player 2" RESET);
    printf("\n\n    ");
    for (int col = 0; col < BOARD_SIZE; col++) printf(" %2d ", col);
    printf("\n");

    print_grid_line("┌", "┬", "┐");
    print_panel(screen, line++);
    printf("\n");

    for (int row = 0; row < BOARD_SIZE; row++) {
        printf(" %2d " GRAY "│" RESET, row);
        for (int col = 0; col < BOARD_SIZE; col++) {
            print_cell(screen->cells[row][col]);
            printf(GRAY "│" RESET);
        }
        print_panel(screen, line++);
        printf("\n");

        if (row < BOARD_SIZE - 1) print_grid_line("├", "┼", "┤");
        else print_grid_line("└", "┴", "┘");
        print_panel(screen, line++);
        printf("\n");
    }

    /* The previous round's result stays up during the first cycle. */
    if (screen->cycle > 1) screen->round_result[0] = '\0';
    if (screen->round_result[0] != '\0') print_server_message(screen->round_result);

    for (int i = 0; i < screen->notice_count; i++) {
        print_server_message(screen->notices[i]);
    }
    screen->notice_count = 0;
}


/* Returns true if the line was part of a board. */
static bool handle_board_line(Screen *screen, const char *line) {
    const char *header = strstr(line, "--- GRIDLOCK");

    if (header != NULL) {
        sscanf(header, "--- GRIDLOCK (Cycle %d)", &screen->cycle);
        screen->rows = 0;
        screen->receiving_board = true;
        return true;
    }

    /* The server sends a blank line just before each board header. */
    if (line[0] == '\0') return true;

    if (!screen->receiving_board) return false;

    if (line[0] == ' ') return true; /* server's column numbers */

    /* A row looks like "7 1 . . X ...": cells start at index 2. */
    if (strlen(line) < 2 + 2 * BOARD_SIZE - 1) return false;

    for (int col = 0; col < BOARD_SIZE; col++) {
        screen->cells[screen->rows][col] = line[2 + 2 * col];
    }

    if (++screen->rows == BOARD_SIZE) {
        screen->receiving_board = false;
        screen->board_ready = true;
    }
    return true;
}


/* Saves messages that the next redraw would otherwise erase. */
static void remember_message(Screen *screen, const char *line) {
    if (strncmp(line, "START:", 6) == 0) {
        sscanf(line, "START:Round %d of %d. You are Player %d",
               &screen->round, &screen->total_rounds, &screen->player);
        screen->notice_count = 0;
        screen->points = 0;
        snprintf(screen->free_ability, sizeof(screen->free_ability), "none");
        screen->pos_row = 7;
        screen->pos_col = screen->player == 1 ? 0 : BOARD_SIZE - 1;

    } else if (strncmp(line, "STATE:", 6) == 0) {
        char free_name[32] = "none";
        sscanf(line, "STATE:Cycle %*d | Your Points: %d | Free: %31s | Pos: (%d,%d)",
               &screen->points, free_name, &screen->pos_row, &screen->pos_col);
        snprintf(screen->free_ability, sizeof(screen->free_ability), "%s", free_name);

    } else if (strncmp(line, "ROUND_OVER:", 11) == 0) {
        snprintf(screen->round_result, NOTICE_SIZE, "%s", line);

    } else if (strncmp(line, "INVALID:", 8) == 0 ||
               strncmp(line, "CAUTION:", 8) == 0 ||
               strncmp(line, "Mystery Block:", 14) == 0) {
        if (screen->notice_count < MAX_NOTICES) {
            snprintf(screen->notices[screen->notice_count++],
                     NOTICE_SIZE, "%s", line);
        }
    }
}


int main(int argc, char *argv[]) {

    if (argc < 3) {
        printf("Usage: %s hostname port_no\n", argv[0]);
        return EXIT_FAILURE;
    }

    char *server_ip = argv[1];
    int port_no = atoi(argv[2]);

    struct hostent *server = gethostbyname(server_ip);

    if (server == NULL) {
        printf("Error: No such host.\n");
        return EXIT_FAILURE;
    }

    int client_socket = socket(AF_INET, SOCK_STREAM, 0);

    if (client_socket < 0) {
        perror("socket");
        return 1;
    }

    struct sockaddr_in server_address = {
        .sin_family = AF_INET,
        .sin_port = htons(port_no)
    };

    memcpy(&server_address.sin_addr.s_addr,
           server->h_addr, server->h_length);

    print_title_screen();
    printf("Connecting to Gridlock server...\n");

    if (connect(client_socket,
                (struct sockaddr *)&server_address,
                sizeof(server_address)) < 0) {

        perror("Connection failed");
        close(client_socket);
        return 1;
    }

    printf("Connected to Gridlock server!\n");

    char buffer[BUFFER_SIZE];
    Screen screen = {0};

    while (1) {

        if (receive_line(client_socket, buffer, BUFFER_SIZE) <= 0) {
            printf("Server disconnected.\n");
            break;
        }

        if (strncmp(buffer, "RESTART_PROMPT:", 15) == 0) {

            char input[100];

            // NEW: Clear any old keyboard input before accepting restart input.
            discard_pending_terminal_input();

            printf("%s%s%s\n", CYAN, buffer + 15, RESET);
            fflush(stdout);

            if (fgets(input, sizeof(input), stdin) == NULL)
                break;

            send(client_socket, input, strlen(input), 0);
            screen.round_result[0] = '\0';
            continue;
        }

        if (!handle_board_line(&screen, buffer)) {
            remember_message(&screen, buffer);

            if (screen.board_ready &&
                (strncmp(buffer, "STATE:", 6) == 0 || strncmp(buffer, "WAIT:", 5) == 0)) {
                draw_screen(&screen);
                screen.board_ready = false;
            }

            if (strncmp(buffer, "STATE:", 6) == 0) {
                printf("\n%s>> YOUR TURN <<%s\n", BOLD GREEN, RESET);
            }

            /* INPUT only tells the client to prompt, so it is not shown. */
            if (strcmp(buffer, "INPUT") != 0) {
                print_server_message(buffer);
            }
            fflush(stdout);
        }

        if (strncmp(buffer, "OVER:", 5) == 0)
            break;

        if (strcmp(buffer, "INPUT") == 0) {

            char input[100];


            discard_pending_terminal_input();

            printf("Enter action "
                   "(0 W = move, 1 D = sprint, "
                   "2 A = jump, 3 = bomb): ");

            fflush(stdout);

            if (fgets(input, sizeof(input), stdin) == NULL)
                break;

            send(client_socket, input, strlen(input), 0);
        }
    }

    close(client_socket);

    return 0;
}
