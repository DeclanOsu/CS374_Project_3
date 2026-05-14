#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <fcntl.h>
#include <signal.h>

#define MAX_LINE     2048
#define MAX_ARGS      512
#define MAX_BG_PROCS  256
// worst case: every 2 chars are "$$" replaced by PID
#define MAX_EXPANDED 6144

// toggles foreground only mode
int fg_only_mode = 0;

// PIDs of background processes still running
pid_t bg_pids[MAX_BG_PROCS];
int bg_count = 0;

// Tracks exit status of the last foreground process
// last_status: 0 = exited normally, 1 = killed
// last_status_val: the actual exit value or signal number
int last_status = 0;
int last_status_val = 0;

// Buffer for $$ expansion
char expanded[MAX_EXPANDED];

struct Command {
    char *args[MAX_ARGS + 1]; // extra space for null terminator
    int argc;
    char *input_file;  // NULL if no input redirection
    char *output_file; // NULL if no output redirection
    int background;  // 1 if & was the last word on the line
};

// SIGTSTP handler: toggles foreground only mode and prints a message.
void handle_SIGTSTP(int signo) {
    if (fg_only_mode == 0) {
        fg_only_mode = 1;
        const char *msg = "\nEntering foreground-only mode (& is now ignored)\n: ";
        write(STDOUT_FILENO, msg, strlen(msg)); //write instead of printf for reentrancy
    } else {
        fg_only_mode = 0;
        const char *msg = "\nExiting foreground-only mode\n: ";
        write(STDOUT_FILENO, msg, strlen(msg));
    }
}

// copies input into out, replacing every "$$" with the shell's PID.

void expand_pid(const char *input, char *out, pid_t pid) {
    char pid_str[32];
    sprintf(pid_str, "%d", (int)pid);
    int pid_len = strlen(pid_str);
    int in_len = strlen(input);

    int i = 0, j = 0;
    while (i < in_len) {
        if (input[i] == '$' && input[i + 1] == '$') {
            // replace $$ with the PID string
            for (int k = 0; k < pid_len; k++)
                out[j++] = pid_str[k];
            i += 2;
        } else {
            out[j++] = input[i++];
        }
    }
    out[j] = '\0';
}

// parses an input line into a Command struct.
// returns 1 on success, 0 if the line should be skipped (blank or comment).
// expands $$ on the whole line first, then tokenizes into args.
int parse_line(char *line, struct Command *cmd, pid_t shell_pid) {
    cmd->argc = 0;
    cmd->input_file = NULL;
    cmd->output_file = NULL;
    cmd->background = 0;
    cmd->args[0] = NULL;

    // strip newline
    int len = strlen(line);
    if (len > 0 && line[len - 1] == '\n')
        line[len - 1] = '\0';

    // skip blank lines and comments
    if (line[0] == '\0' || line[0] == '#') return 0;

    // expand $$ before tokenizing
    expand_pid(line, expanded, shell_pid);

    char *token = strtok(expanded, " \t");
    while (token != NULL) {
        if (strcmp(token, "<") == 0) {
            token = strtok(NULL, " \t");
            if (token) cmd->input_file = token;
        } else if (strcmp(token, ">") == 0) {
            token = strtok(NULL, " \t");
            if (token) cmd->output_file = token;
        } else {
            if (cmd->argc < MAX_ARGS)
                cmd->args[cmd->argc++] = token;
        }
        token = strtok(NULL, " \t");
    }

    cmd->args[cmd->argc] = NULL;

    // if the last argument is "&", flag as background and remove it
    if (cmd->argc > 0 && strcmp(cmd->args[cmd->argc - 1], "&") == 0) {
        cmd->background = 1;
        cmd->args[--cmd->argc] = NULL;
    }

    return (cmd->argc > 0) ? 1 : 0;
}

void add_bg_pid(pid_t pid) {
    if (bg_count < MAX_BG_PROCS)
        bg_pids[bg_count++] = pid;
}

void remove_bg_pid(pid_t pid) {
    for (int i = 0; i < bg_count; i++) {
        if (bg_pids[i] == pid) {
            bg_pids[i] = bg_pids[--bg_count];
            return;
        }
    }
}

// checks all background processes for completion without blocking.
// prints a status message for any that have finished.
void reap_background_processes(void) {
    int status;
    for (int i = bg_count - 1; i >= 0; i--) {
        pid_t pid = waitpid(bg_pids[i], &status, WNOHANG);
        if (pid > 0) {
            if (WIFEXITED(status))
                printf("background pid %d is done: exit value %d\n", (int)pid, WEXITSTATUS(status));
            else if (WIFSIGNALED(status))
                printf("background pid %d is done: terminated by signal %d\n", (int)pid, WTERMSIG(status));
            fflush(stdout);
            remove_bg_pid(pid);
        }
    }
}

// kills background processes and exits the shell
void builtin_exit(void) {
    for (int i = 0; i < bg_count; i++)
        kill(bg_pids[i], SIGTERM);
    exit(0);
}

// changes directory to HOME (no args) or to the given path
void builtin_cd(struct Command *cmd) {
    const char *target;
    if (cmd->argc == 1) {
        target = getenv("HOME");
        if (!target) {
            fprintf(stderr, "cd: HOME not set\n");
            fflush(stderr);
            return;
        }
    } else {
        target = cmd->args[1];
    }
    if (chdir(target) != 0) {
        perror("cd");
        fflush(stderr);
    }
}

// prints the exit value or signal number of the last foreground process
void builtin_status(void) {
    if (last_status == 0)
        printf("exit value %d\n", last_status_val);
    else
        printf("terminated by signal %d\n", last_status_val);
    fflush(stdout);
}

void execute_command(struct Command *cmd,
                     struct sigaction *sa_ignore,
                     struct sigaction *sa_default) {
    int run_bg = cmd->background && !fg_only_mode;

    pid_t child_pid = fork();

    if (child_pid == -1) {
        perror("fork");
        fflush(stderr);
        last_status = 0;
        last_status_val = 1;
        return;
    }

    if (child_pid == 0) {
        // foreground child: restore SIGINT so Ctrl-C kills it.
        // all children ignore SIGTSTP.
        if (!run_bg)
            sigaction(SIGINT, sa_default, NULL);
        sigaction(SIGTSTP, sa_ignore, NULL);

        // input redirection
        if (cmd->input_file) {
            int fd_in = open(cmd->input_file, O_RDONLY);
            if (fd_in == -1) {
                fprintf(stderr, "cannot open %s for input\n", cmd->input_file);
                fflush(stderr);
                exit(1);
            }
            dup2(fd_in, STDIN_FILENO);
            close(fd_in);
        } else if (run_bg) {
            // no input specified for background process: uses /dev/null
            int fd_null = open("/dev/null", O_RDONLY);
            dup2(fd_null, STDIN_FILENO);
            close(fd_null);
        }

        // output redirection
        if (cmd->output_file) {
            int fd_out = open(cmd->output_file, O_WRONLY | O_CREAT | O_TRUNC, 0644);
            if (fd_out == -1) {
                fprintf(stderr, "cannot open %s for output\n", cmd->output_file);
                fflush(stderr);
                exit(1);
            }
            dup2(fd_out, STDOUT_FILENO);
            close(fd_out);
        } else if (run_bg) {
            // no output specified for background process, uses /dev/null
            int fd_null = open("/dev/null", O_WRONLY);
            dup2(fd_null, STDOUT_FILENO);
            close(fd_null);
        }

        execvp(cmd->args[0], cmd->args);

        // execvp only returns if it failed
        fprintf(stderr, "%s: no such file or directory\n", cmd->args[0]);
        fflush(stderr);
        exit(1);
    }

    // parent: print PID and track background process, or wait for foreground
    if (run_bg) {
        printf("background pid is %d\n", (int)child_pid);
        fflush(stdout);
        add_bg_pid(child_pid);
    } else {
        int status = 0;
        pid_t result;
        // loop until child finishes
        do {
            result = waitpid(child_pid, &status, 0);
        } while (result == -1);

        if (WIFEXITED(status)) {
            last_status = 0;
            last_status_val = WEXITSTATUS(status);
        } else if (WIFSIGNALED(status)) {
            last_status = 1;
            last_status_val = WTERMSIG(status);
            printf("terminated by signal %d\n", last_status_val);
            fflush(stdout);
        }
    }
}

int main(void) {
    pid_t shell_pid = getpid();

    // Parent shell ignores SIGINT
    struct sigaction sa_ignore;
    sa_ignore.sa_handler = SIG_IGN;
    sigemptyset(&sa_ignore.sa_mask);
    sa_ignore.sa_flags = 0;
    sigaction(SIGINT, &sa_ignore, NULL);

    // restore default SIGINT behavior in foreground children
    struct sigaction sa_default;
    sa_default.sa_handler = SIG_DFL;
    sigemptyset(&sa_default.sa_mask);
    sa_default.sa_flags = 0;

    // parent shell catches SIGTSTP to toggle foreground-only mode
    struct sigaction sa_tstp;
    sa_tstp.sa_handler = handle_SIGTSTP;
    sigemptyset(&sa_tstp.sa_mask);
    sa_tstp.sa_flags = 0;
    sigaction(SIGTSTP, &sa_tstp, NULL);

    char line[MAX_LINE + 1];
    struct Command cmd;

    while (1) {
        // check for finished background processes before each prompt
        reap_background_processes();

        printf(": ");
        fflush(stdout);

        if (fgets(line, sizeof(line), stdin) == NULL) {
            // EOF or interrupted by signal, loop back to start
            clearerr(stdin);
            printf("\n");
            fflush(stdout);
            continue;
        }

        if (!parse_line(line, &cmd, shell_pid))
            continue;

        if (strcmp(cmd.args[0], "exit") == 0)
            builtin_exit();
        else if (strcmp(cmd.args[0], "cd") == 0)
            builtin_cd(&cmd);
        else if (strcmp(cmd.args[0], "status") == 0)
            builtin_status();
        else
            execute_command(&cmd, &sa_ignore, &sa_default);
    }

    return 0;
}

