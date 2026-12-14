#if defined(__linux__)
#else
#define _POSIX_C_SOURCE 200809L
#endif


#include "vtsh.h"

#include <errno.h>
#include <inttypes.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

struct child_command {
  char **argv;
  int input;
  int next_read;
  int output;
  rlim_t file_limit;
};

static bool parse_options(int argc, char **argv, rlim_t *limit) {
  if (argc == 1)
    return true;
  if (argc == 3 && strcmp(argv[1], "--fsize") == 0 &&
      argv[2][0] >= '0' && argv[2][0] <= '9') {
    char *end;
    errno = 0;
    uintmax_t value = strtoumax(argv[2], &end, 10);
    if (!errno && !*end && (uintmax_t)(rlim_t)value == value &&
        value < (uintmax_t)RLIM_INFINITY) {
      *limit = (rlim_t)value;
      return true;
    }
  }
  fprintf(stderr, "Usage: %s [--fsize bytes]\n", argv[0]);
  return false;
}

static bool is_operator(const char *word) {
  return strcmp(word, "|") == 0 || strcmp(word, "&&") == 0;
}

static bool parse_line(char *line, char **words, size_t *count) {
  const char *spaces = " \t\r\n\v\f";
  char *save;
  bool expecting_command = true;
  for (char *word = strtok_r(line, spaces, &save); word;
       word = strtok_r(NULL, spaces, &save)) {
    if (strcmp(word, "&") == 0 || strcmp(word, "||") == 0 ||
        strcmp(word, ";") == 0) {
      fprintf(stderr, "vtsh: unsupported operator: %s\n", word);
      return false;
    }
    bool separator = is_operator(word);
    if (separator && expecting_command) {
      fprintf(stderr, "vtsh: missing command before %s\n", word);
      return false;
    }
    words[(*count)++] = word;
    expecting_command = separator;
  }
  if (*count && expecting_command) {
    fprintf(stderr, "vtsh: missing command after %s\n", words[*count - 1]);
    return false;
  }
  words[*count] = NULL;
  return true;
}

static bool run_builtin(char **argv, int *status, bool *exit_requested) {
  if (strcmp(argv[0], "exit") == 0) {
    if (argv[1]) {
      fprintf(stderr, "vtsh: exit: expected no arguments\n");
      *status = 2;
    } else {
      *exit_requested = true;
    }
    return true;
  }
  if (strcmp(argv[0], "cd") != 0)
    return false;

  const char *directory = argv[1] ? argv[1] : getenv("HOME");
  *status = 1;
  if (argv[1] && argv[2])
    fprintf(stderr, "vtsh: cd: expected at most one directory\n");
  else if (!directory)
    fprintf(stderr, "vtsh: cd: HOME is unset\n");
  else if (chdir(directory) < 0)
    perror("vtsh: cd");
  else
    *status = 0;
  return true;
}

static bool redirect_fd(int source, int target) {
  if (source < 0 || source == target)
    return true;
  int result = dup2(source, target);
  close(source);
  return result >= 0;
}

static int child_main(void *data) {
  struct sigaction action = {.sa_handler = SIG_DFL};
  sigemptyset(&action.sa_mask);
  if (sigaction(SIGINT, &action, NULL) < 0) {
    perror("vtsh: sigaction");
    return 125;
  }

  const struct child_command *command = data;
  if (command->next_read >= 0)
    close(command->next_read);
  if (!redirect_fd(command->input, STDIN_FILENO) ||
      !redirect_fd(command->output, STDOUT_FILENO)) {
    perror("vtsh: dup2");
    return 125;
  }

  int status = 0;
  bool exit_requested = false;
  if (run_builtin(command->argv, &status, &exit_requested))
    return status;

  if (command->file_limit != RLIM_INFINITY) {
    struct rlimit limit = {command->file_limit, command->file_limit};
    if (setrlimit(RLIMIT_FSIZE, &limit) < 0) {
      perror("vtsh: RLIMIT_FSIZE");
      return 125;
    }
  }

  execvp(command->argv[0], command->argv);
  int error = errno;
  fprintf(stderr, "vtsh: %s: %s\n", command->argv[0], strerror(error));
  return error == ENOENT ? 127 : 126;
}

static pid_t spawn(struct child_command *command) {
#if defined(__linux__)
  const size_t stack_size = 1024 * 1024;
  char *stack = malloc(stack_size);
  if (!stack) {
    perror("vtsh: child stack");
    return -1;
  }
  pid_t child = clone(child_main, stack + stack_size, SIGCHLD, command);
  if (child < 0)
    perror("vtsh: clone");
  free(stack);
#else
  pid_t child = fork();
  if (child == 0)
    _exit(child_main(command));
  if (child < 0)
    perror("vtsh: fork");
#endif
  return child;
}

static int wait_for_child(pid_t child, bool *interrupted) {
  int status;
  while (waitpid(child, &status, 0) < 0) {
    if (errno == EINTR)
      continue;
    perror("vtsh: waitpid");
    return 125;
  }
  if (WIFEXITED(status))
    return WEXITSTATUS(status);
  int signal_number = WTERMSIG(status);
  if (signal_number == SIGINT)
    *interrupted = true;
  return 128 + signal_number;
}

static int run_pipeline(char **words, size_t count, rlim_t file_limit,
                        int previous_status, bool *exit_requested) {
  size_t stages = 1;
  for (size_t i = 0; i < count; ++i)
    if (strcmp(words[i], "|") == 0)
      ++stages;

  if (stages == 1 && run_builtin(words, &previous_status, exit_requested))
    return previous_status;

  pid_t *children = calloc(stages, sizeof(*children));
  if (!children) {
    perror("vtsh: child list");
    return 125;
  }

  size_t launched = 0;
  int input = -1;
  char **argv = words;
  for (size_t i = 0; i <= count; ++i) {
    if (i < count && strcmp(words[i], "|") != 0)
      continue;
    words[i] = NULL;

    int next[2] = {-1, -1};
    if (i < count && pipe(next) < 0) {
      perror("vtsh: pipe");
      break;
    }
    struct child_command command = {argv, input, next[0], next[1], file_limit};
    pid_t child = spawn(&command);
    if (input >= 0)
      close(input);
    if (next[1] >= 0)
      close(next[1]);
    input = next[0];
    if (child < 0)
      break;

    children[launched++] = child;
    argv = words + i + 1;
  }

  if (input >= 0)
    close(input);
  if (launched != stages)
    for (size_t i = 0; i < launched; ++i)
      kill(children[i], SIGKILL);

  int status = 125;
  bool interrupted = false;
  for (size_t i = 0; i < launched; ++i)
    status = wait_for_child(children[i], &interrupted);
  free(children);
  if (interrupted && isatty(STDIN_FILENO) && isatty(STDOUT_FILENO))
    fputc('\n', stdout);
  return launched == stages ? status : 125;
}

static int run_line(char **words, size_t count, rlim_t file_limit, int status,
                    bool *exit_requested) {
  size_t start = 0;
  for (size_t end = 0; end <= count; ++end) {
    if (end < count && strcmp(words[end], "&&") != 0)
      continue;
    words[end] = NULL;
    status = run_pipeline(words + start, end - start, file_limit, status,
                          exit_requested);
    if (status != 0 || *exit_requested)
      break;
    start = end + 1;
  }
  return status;
}

int vtsh_run(int argc, char **argv) {
  rlim_t file_limit = RLIM_INFINITY;
  if (!parse_options(argc, argv, &file_limit))
    return 2;

  struct sigaction action = {.sa_handler = SIG_IGN};
  sigemptyset(&action.sa_mask);
  if (sigaction(SIGINT, &action, NULL) < 0) {
    perror("vtsh: sigaction");
    return 1;
  }

  char *line = NULL;
  size_t capacity = 0;
  int status = 0;
  bool exit_requested = false;
  int interactive = isatty(STDIN_FILENO);

  setvbuf(stdin, NULL, _IONBF, 0);
  while (!exit_requested) {
    if (interactive) {
      fputs("vtsh> ", stdout);
      fflush(stdout);
    }

    ssize_t length = getline(&line, &capacity, stdin);
    if (length < 0) {
      if (!feof(stdin)) {
        perror("vtsh: getline");
        status = 1;
      }
      break;
    }

    char **words = calloc((size_t)length / 2 + 2, sizeof(*words));
    if (!words) {
      perror("vtsh: calloc");
      status = 1;
      break;
    }
    size_t count = 0;
    if (!parse_line(line, words, &count))
      status = 2;
    else if (count)
      status = run_line(words, count, file_limit, status, &exit_requested);
    free(words);
  }

  free(line);
  return status;
}
