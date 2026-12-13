#define _XOPEN_SOURCE 700
#define _POSIX_C_SOURCE 200809L

#include <curses.h>
#include <dirent.h>
#include <limits.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#include <unicode/uchar.h>
#include <unicode/unorm2.h>
#include <unicode/ustring.h>
#include <unicode/utf16.h>

#include "CommonFiles.h"
#include "datamodules/DataFirstName.h"

#define FIELD_CAPACITY 1025
#define UNICODE_CAPACITY 65536

typedef struct {
  const char *csv_path;
  const FirstNameHashTable *table;
  size_t ids_found;
  size_t rows_not_found;
  size_t rows_checked;
  double seconds;
  int error;
} Worker;

static double elapsed_seconds(struct timespec start, struct timespec end) {
  return (double)(end.tv_sec - start.tv_sec) +  (double)(end.tv_nsec - start.tv_nsec) / 1e9;
}

/* Extract the first CSV field, supporting quoted fields and doubled quotes. */
static int get_first_csv_field(const char *line, char *field, size_t capacity) {
  size_t input = 0;
  size_t output = 0;
  int quoted = 0;

  if (line[0] == '"') {
	  quoted = 1;
    input = 1;
  }

  while (line[input] != '\0') {
    char c = line[input++];

    if (quoted) {
      if (c == '"') {
        if (line[input] == '"') {
          input++;
          c = '"';
        } else {
          break;
        }
      }
    } else if (c == ',') {
      break;
    }

    if (output + 1 >= capacity) return -1;
    field[output++] = c;
  }

  field[output] = '\0';
  return 0;
}

/* "Élodie Smith" becomes "ElodieSmith". */
static int compress_name(const char *source, char *destination,	size_t destination_capacity) { 
  UErrorCode error = U_ZERO_ERROR;
  UChar unicode[UNICODE_CAPACITY];
  UChar decomposed[UNICODE_CAPACITY];
  int32_t unicode_length = 0;

  u_strFromUTF8(unicode, UNICODE_CAPACITY, &unicode_length, source, -1, &error);
  if (U_FAILURE(error)) return -1;

  error = U_ZERO_ERROR;
  const UNormalizer2 *normalizer = unorm2_getNFDInstance(&error);
  if (U_FAILURE(error)) return -1;

  int32_t decomposed_length = unorm2_normalize(normalizer, unicode, unicode_length, decomposed, UNICODE_CAPACITY, &error);
  if (U_FAILURE(error)) return -1;

  size_t output = 0;

  for (int32_t i = 0; i < decomposed_length;) {
	  UChar32 cp;
	  U16_NEXT(decomposed, i, decomposed_length, cp);

	  int8_t category = u_charType(cp);
	  if (category == U_NON_SPACING_MARK || category == U_COMBINING_SPACING_MARK || category == U_ENCLOSING_MARK) continue;
	  if ((cp >= 'A' && cp <= 'Z') || (cp >= 'a' && cp <= 'z') || (cp >= '0' && cp <= '9')) {
	  	if (output + 1 >= destination_capacity) return -1;
      destination[output++] = (char)cp;
    }
  }

  destination[output] = '\0';
  return 0;
}

/* Parse and look up a CSV row without printing individual results. */
static int process_csv_row(const char *line, Worker *worker) {
  char text[FIELD_CAPACITY];
  char compressed[FIELD_CAPACITY];
  char query[FIELD_CAPACITY * 2 + 2];

  if (get_first_csv_field(line, text, sizeof text) != 0) return -1;

  /* Skip common first-column header names. */
  if (worker->rows_checked == 0 && (strcmp(text, "FirstName") == 0 || strcmp(text, "first_name") == 0 || 
  		strcmp(text, "DataFirstName_Text") == 0)) return 0;
  if (compress_name(text, compressed, sizeof compressed) != 0) return -1;

  int n = snprintf(query, sizeof query, "%s,%s", text, compressed);
  if (n < 0 || (size_t)n >= sizeof query) return -1;

  DataFirstName record = {0};
  if (ParseFirstNameQuery(query, &record) != EXIT_SUCCESS) {
  	printf("Query: %s\n", query);
    return -1;
  }

  FirstNameMatch match = FindFirstNameID(worker->table, &record);
  worker->rows_checked++;

  if (match.status == RECORD_FOUND || match.status == RECORD_DUPLICATE) {
  	worker->ids_found += match.count;
  } else if (match.status == RECORD_NOT_FOUND) {
    worker->rows_not_found++;
  } else {
    FreeFirstNameMatch(&match);
    return -1;
  }

  FreeFirstNameMatch(&match);
  return 0;
}

/* Thread 1: read and process each CSV row as it is read. */
static void *process_line_by_line(void *argument) {
  Worker *worker = argument;
  struct timespec start, end;

  clock_gettime(CLOCK_MONOTONIC, &start);

  FILE *fp = fopen(worker->csv_path, "r");
  if (!fp) {
    worker->error = 1;
    goto finished;
  }

  char *line = NULL;
  size_t capacity = 0;
  ssize_t length;

  while ((length = getline(&line, &capacity, fp)) != -1) {
    (void)length;
    if (process_csv_row(line, worker) != 0) worker->error = 1;
  }

  if (ferror(fp)) worker->error = 1;

  free(line);
  fclose(fp);

finished:
  clock_gettime(CLOCK_MONOTONIC, &end);
  worker->seconds = elapsed_seconds(start, end);
  return NULL;
}

/* Thread 2: load the entire CSV into memory, then process its rows. */
static void *load_then_process(void *argument) {
  Worker *worker = argument;
  struct timespec start, end;

  clock_gettime(CLOCK_MONOTONIC, &start);

  FILE *fp = fopen(worker->csv_path, "rb");
  if (!fp) {
    worker->error = 1;
    goto finished;
  }

  char *data = NULL;
  size_t used = 0;
  size_t capacity = 0;
  char chunk[8192];
  size_t bytes_read;

  while ((bytes_read = fread(chunk, 1, sizeof chunk, fp)) > 0) {
    if (bytes_read > SIZE_MAX - used - 1) {
      worker->error = 1;
      break;
    }

    size_t needed = used + bytes_read + 1;
    if (needed > capacity) {
      size_t new_capacity = capacity ? capacity : 16384;

      while (new_capacity < needed) {
        if (new_capacity > SIZE_MAX / 2) {
          new_capacity = needed;
          break;
        }
        new_capacity *= 2;
      }

      char *grown = realloc(data, new_capacity);
      if (!grown) {
        worker->error = 1;
        break;
      }

      data = grown;
      capacity = new_capacity;
    }

    memcpy(data + used, chunk, bytes_read);
    used += bytes_read;
  }

  if (ferror(fp)) worker->error = 1;
  fclose(fp);

  if (!worker->error) {
    if (!data) {
      data = malloc(1);
      if (!data) worker->error = 1;
    }

		if (!worker->error) {
			data[used] = '\0';
			char *line = data;

			for (size_t i = 0; i < used; i++) {
				if (data[i] == '\n') {
				  data[i] = '\0';
				  if (process_csv_row(line, worker) != 0) worker->error = 1;
				  line = data + i + 1;
				}
			}

			if (line < data + used && process_csv_row(line, worker) != 0)	worker->error = 1;
		}
	}

  free(data);

finished:
  clock_gettime(CLOCK_MONOTONIC, &end);
  worker->seconds = elapsed_seconds(start, end);
  return NULL;
}

static void free_files(char **files, size_t count) {
  for (size_t i = 0; i < count; i++) free(files[i]);
  free(files);
}

static int choose_file(const char *directory, char ***files_out, size_t *count_out, size_t *selected_out) {
  DIR *dir = opendir(directory);
  if (!dir) {
	  perror(directory);
	  return -1;
  }

  char **files = NULL;
  size_t count = 0;
  struct dirent *entry;

  while ((entry = readdir(dir)) != NULL) {
    if (entry->d_name[0] == '.') continue;

    char path[PATH_MAX];
    int n = snprintf(path, sizeof path, "%s/%s", directory, entry->d_name);
    if (n < 0 || (size_t)n >= sizeof path) continue;

    struct stat st;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) continue;

    char **grown = realloc(files, (count + 1) * sizeof *files);
    if (!grown) {
      perror("realloc");
      closedir(dir);
      free_files(files, count);
      return -1;
    }
    files = grown;

    files[count] = strdup(entry->d_name);
    if (!files[count]) {
      perror("strdup");
      closedir(dir);
      free_files(files, count);
      return -1;
    }
    count++;
  }

  closedir(dir);

  if (count == 0) {
    fprintf(stderr, "No files found in %s\n", directory);
    free(files);
    return -1;
  }

  size_t selected = 0;
  initscr();
  cbreak();
  noecho();
  keypad(stdscr, TRUE);

  for (;;) {
	  clear();
	  mvprintw(0, 0, "Choose a CSV file (Up/Down, Enter, q to quit)");

	  int visible = LINES > 2 ? LINES - 2 : 0;
	  size_t first = 0;
	  if (visible > 0 && selected >= (size_t)visible) first = selected - (size_t)visible + 1;

	  for (size_t row = 0; row < (size_t)visible && first + row < count; row++) {
      size_t index = first + row;
      if (index == selected) attron(A_REVERSE);
      mvprintw((int)row + 2, 2, "%s", files[index]);
      if (index == selected) attroff(A_REVERSE);
	  }

	  int key = getch();

	  if (key == 'q' || key == 'Q') {
      endwin();
      free_files(files, count);
      return 0;
	  } else if (key == KEY_UP && selected > 0) {
      selected--;
	  } else if (key == KEY_DOWN && selected + 1 < count) {
      selected++;
	  } else if (key == '\n' || key == KEY_ENTER) {
      endwin();
      *files_out = files;
      *count_out = count;
      *selected_out = selected;
      return 1;
	  }
	}
}

int main(int argc, char **argv) {
  if (argc != 3 || strlen(argv[1]) != 2 || strlen(argv[2]) != 8) {
    fprintf(stderr, "Usage: %s <STATE> <YYYYMMDD>\n", argv[0]);
    return EXIT_FAILURE;
  }

  const char *home = getenv("HOME");
  if (!home) {
    fprintf(stderr, "HOME is not set\n");
    return EXIT_FAILURE;
  }

  char directory[PATH_MAX];
  int n = snprintf(directory, sizeof directory, "%s/VoterFiles/%.2s/%.8s", home, argv[1], argv[2]);
  if (n < 0 || (size_t)n >= sizeof directory) {
    fprintf(stderr, "Directory path is too long\n");
    return EXIT_FAILURE;
  }

  char **files = NULL;
  size_t file_count = 0;
  size_t selected = 0;

  int choice = choose_file(directory, &files, &file_count, &selected);
  if (choice <= 0) return choice == 0 ? EXIT_SUCCESS : EXIT_FAILURE;

  char csv_path[PATH_MAX];
  n = snprintf(csv_path, sizeof csv_path, "%s/%s", directory, files[selected]);
  free_files(files, file_count);

  if (n < 0 || (size_t)n >= sizeof csv_path) {
    fprintf(stderr, "Selected file path is too long\n");
    return EXIT_FAILURE;
  }

  MYSQL *db = DealDB();
  if (!db) return EXIT_FAILURE;

  DataFirstName *rows = NULL;
  size_t row_count = 0;

  if (LoadFirstNameIntoMemory(db, &rows, &row_count) != EXIT_SUCCESS) {
    fprintf(stderr, "Could not load first-name records\n");
    mysql_close(db);
    return EXIT_FAILURE;
  }

  FirstNameHashTable *table = BuildFirstNameHashTable(rows, row_count);
  if (!table) {
    fprintf(stderr, "Could not build first-name hash table\n");
    free(rows);
    mysql_close(db);
    return EXIT_FAILURE;
  }

  Worker line_worker = {.csv_path = csv_path, .table = table};
  Worker memory_worker = {.csv_path = csv_path, .table = table};
  pthread_t line_thread;
  pthread_t memory_thread;

  int rc = pthread_create(&line_thread, NULL, process_line_by_line, &line_worker);
  if (rc != 0) {
    fprintf(stderr, "Could not create line-by-line thread: %s\n", strerror(rc));
    FreeFirstNameHashTable(table);
    free(rows);
    mysql_close(db);
    return EXIT_FAILURE;
  }

  rc = pthread_create(&memory_thread, NULL, load_then_process, &memory_worker);
  if (rc != 0) {
    fprintf(stderr, "Could not create whole-file thread: %s\n", strerror(rc));
    pthread_join(line_thread, NULL);
    FreeFirstNameHashTable(table);
    free(rows);
    mysql_close(db);
    return EXIT_FAILURE;
  }

  pthread_join(line_thread, NULL);
  pthread_join(memory_thread, NULL);

  if (line_worker.error || memory_worker.error) {
	  fprintf(stderr, "One or both CSV processing threads encountered an error\n");
  }

  printf("Line by line: %zu IDs found; %zu rows not found; %.3f seconds\n",
         line_worker.ids_found, line_worker.rows_not_found, line_worker.seconds);
  printf("Whole file:   %zu IDs found; %zu rows not found; %.3f seconds\n",
         memory_worker.ids_found, memory_worker.rows_not_found, memory_worker.seconds);

  int status = (line_worker.error || memory_worker.error) ? EXIT_FAILURE : EXIT_SUCCESS;

  FreeFirstNameHashTable(table);
  free(rows);
  mysql_close(db);
  return status;
}