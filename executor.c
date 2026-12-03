/*
 * Operating Systems - Final Project: Mini Shell
 * executor.c: runs the command table.
 * Implementation of Part 2, Part 3 and wildcard bonus.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <signal.h>
#include <errno.h>
#include <fcntl.h>
#include <dirent.h>
#include <fnmatch.h>
#include <sys/wait.h>
#include <sys/types.h>

#include "command.h"

void log_init(void);
int yyparse(void);

/* Apply file redirections in a child process. Pipeline descriptors are
 * connected first; explicit redirections then take precedence. */
static int apply_redirections(const Command *c, int index)
{
    int last = (index == c->count - 1);
    int fd;

    if (index == 0 && c->in_file != NULL) {
        fd = open_input_file(c->in_file);
        if (fd < 0) return -1;
        if (dup2(fd, STDIN_FILENO) < 0) {
            perror("dup2 input");
            close(fd);
            return -1;
        }
        close(fd);
    }

    if (last && c->out_file != NULL) {
        fd = open_output_file(c->out_file, c->append);
        if (fd < 0) return -1;
        if (dup2(fd, STDOUT_FILENO) < 0) {
            perror("dup2 output");
            close(fd);
            return -1;
        }
        /* >& and >>& use the same open file description for stdout/stderr. */
        if (c->err_file != NULL && strcmp(c->err_file, c->out_file) == 0) {
            if (dup2(fd, STDERR_FILENO) < 0) {
                perror("dup2 error");
                close(fd);
                return -1;
            }
        }
        close(fd);
    } else if (last && c->err_file != NULL) {
        fd = open_output_file(c->err_file, c->append);
        if (fd < 0) return -1;
        if (dup2(fd, STDERR_FILENO) < 0) {
            perror("dup2 error");
            close(fd);
            return -1;
        }
        close(fd);
    }

    return 0;
}

static void wait_for_child(pid_t pid)
{
    int status;
    pid_t result;

    do {
        result = waitpid(pid, &status, 0);
    } while (result < 0 && errno == EINTR);

    if (result == pid) {
        /* If SIGCHLD reaped it first, this wait returns ECHILD instead. */
        log_child_exit(pid, status);
    } else if (result < 0 && errno != ECHILD) {
        perror("waitpid");
    }
}

void command_execute(Command *c)
{
    pid_t last_pid = -1;
    int previous_read = -1;

    if (c->count == 0) {
        prompt();
        return;
    }

    if (handle_builtin(c)) {
        command_clear(c);
        prompt();
        return;
    }

    fflush(NULL);

    for (int i = 0; i < c->count; i++) {
        int pipefd[2] = {-1, -1};
        int has_next = (i < c->count - 1);

        if (has_next && pipe(pipefd) < 0) {
            perror("pipe");
            if (previous_read >= 0) close(previous_read);
            break;
        }

        pid_t pid = fork();
        if (pid < 0) {
            perror("fork");
            if (previous_read >= 0) close(previous_read);
            if (pipefd[0] >= 0) close(pipefd[0]);
            if (pipefd[1] >= 0) close(pipefd[1]);
            break;
        }

        if (pid == 0) {
            /* Child: connect the previous pipe to stdin. */
            if (previous_read >= 0 && dup2(previous_read, STDIN_FILENO) < 0) {
                perror("dup2 pipe input");
                _exit(1);
            }
            /* Connect this command's stdout to the next pipe. */
            if (has_next && dup2(pipefd[1], STDOUT_FILENO) < 0) {
                perror("dup2 pipe output");
                _exit(1);
            }

            if (previous_read >= 0) close(previous_read);
            if (pipefd[0] >= 0) close(pipefd[0]);
            if (pipefd[1] >= 0) close(pipefd[1]);

            if (apply_redirections(c, i) < 0)
                _exit(1);

            exec_simple_command(c->cmds[i]);
        }

        /* Parent: it must close every pipe end it no longer needs. */
        last_pid = pid;
        if (previous_read >= 0)
            close(previous_read);
        if (pipefd[1] >= 0)
            close(pipefd[1]);
        previous_read = has_next ? pipefd[0] : -1;
    }

    if (previous_read >= 0)
        close(previous_read);

    if (!c->background && last_pid > 0)
        wait_for_child(last_pid);

    command_clear(c);
    prompt();
}

/* Return 1 if the command was a built-in, otherwise 0. */
int handle_builtin(Command *c)
{
    if (c->count != 1 || c->cmds[0]->argc == 0)
        return 0;

    char **args = c->cmds[0]->args;

    if (strcmp(args[0], "exit") == 0) {
        printf("Good bye!!\n");
        fflush(stdout);
        exit(0);
    }

    if (strcmp(args[0], "cd") == 0) {
        const char *dir = args[1] ? args[1] : getenv("HOME");
        if (dir == NULL) {
            fprintf(stderr, "cd: HOME is not set\n");
        } else if (chdir(dir) < 0) {
            perror("cd");
        }
        return 1;
    }

    return 0;
}

/* Reap all children that have finished; log_child_exit is signal-safe. */
static void sigchld_handler(int sig)
{
    int saved_errno = errno;
    int status;
    pid_t pid;
    (void)sig;

    while ((pid = waitpid(-1, &status, WNOHANG)) > 0)
        log_child_exit(pid, status);

    errno = saved_errno;
}

void setup_signals(void)
{
    struct sigaction sa;

    signal(SIGINT, SIG_IGN);

    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = sigchld_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART | SA_NOCLDSTOP;

    if (sigaction(SIGCHLD, &sa, NULL) < 0)
        perror("sigaction SIGCHLD");
}

/* Expand a wildcard in the final path component while scanning its directory. */
void add_arg_with_wildcards(SimpleCommand *sc, char *arg)
{
    if (strchr(arg, '*') == NULL && strchr(arg, '?') == NULL) {
        simple_command_add_arg(sc, arg);
        return;
    }

    char *slash = strrchr(arg, '/');
    char *directory = NULL;
    const char *pattern;
    const char *prefix;
    size_t prefix_len;

    if (slash != NULL) {
        size_t dir_len = (size_t)(slash - arg);
        directory = (char *)malloc(dir_len + 2);
        if (directory == NULL) {
            simple_command_add_arg(sc, arg);
            return;
        }
        if (dir_len == 0) {
            strcpy(directory, "/");
        } else {
            memcpy(directory, arg, dir_len);
            directory[dir_len] = '\0';
        }
        pattern = slash + 1;
        prefix = arg;
        prefix_len = (size_t)(slash - arg) + 1;
    } else {
        directory = strdup(".");
        pattern = arg;
        prefix = "";
        prefix_len = 0;
    }

    DIR *dir = opendir(directory);
    free(directory);
    if (dir == NULL) {
        simple_command_add_arg(sc, arg);
        return;
    }

    char **matches = NULL;
    size_t count = 0;
    struct dirent *entry;
    int show_hidden = (pattern[0] == '.');

    while ((entry = readdir(dir)) != NULL) {
        if (!show_hidden && entry->d_name[0] == '.')
            continue;
        if (fnmatch(pattern, entry->d_name, 0) != 0)
            continue;

        size_t name_len = strlen(entry->d_name);
        char *full_name = (char *)malloc(prefix_len + name_len + 1);
        if (full_name == NULL)
            continue;
        if (prefix_len > 0)
            memcpy(full_name, prefix, prefix_len);
        memcpy(full_name + prefix_len, entry->d_name, name_len + 1);

        char **new_matches = (char **)realloc(matches, (count + 1) * sizeof(char *));
        if (new_matches == NULL) {
            free(full_name);
            break;
        }
        matches = new_matches;
        matches[count++] = full_name;
    }
    closedir(dir);

    if (count == 0) {
        free(matches);
        simple_command_add_arg(sc, arg);
        return;
    }

    /* readdir order is filesystem-dependent; sort like a normal shell glob. */
    for (size_t i = 0; i < count; i++) {
        for (size_t j = i + 1; j < count; j++) {
            if (strcmp(matches[i], matches[j]) > 0) {
                char *tmp = matches[i];
                matches[i] = matches[j];
                matches[j] = tmp;
            }
        }
    }

    free(arg);
    for (size_t i = 0; i < count; i++)
        simple_command_add_arg(sc, matches[i]);
    free(matches);
}

int main(void)
{
    log_init();
    setup_signals();
    prompt();
    yyparse();
    printf("\nGood bye!!\n");
    return 0;
}
