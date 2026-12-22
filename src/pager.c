#include "pager.h"
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <errno.h>

pager_t* pager_open(const char *filepath){
  if (filepath == NULL) return NULL;
  int fd = open(filepath, O_RDWR | O_CREAT, S_IRUSR | S_IWUSR);
  if (fd < 0){
    perror("Pager: Failed to open/create storage file.");
      return NULL;
  }
  struct stat st;
  if (fstat(fd, &st)<0){
    perror("Pager: Failed to determine storage file status.");
    if (close(fd) < 0) perror("Pager: Failed to close storage file.");
    return NULL;
  }

  pager_t *pager = malloc(sizeof(pager_t));
  if (pager == NULL){
    if (close(fd) < 0) perror("Pager: Failed to close storage file.");
    return NULL;
  }
  pager->file_fd = fd;

  if (st.st_size % PAGE_SIZE != 0){
    printf("Pager Warning: File size is not multiple of 4KB Page bounds. Aligning...\n");
  }
  pager->total_pages = st.st_size / PAGE_SIZE;
  return pager;
}

int pager_read_page(pager_t *pager, uint64_t page_id, void *page_buffer){
  if (pager == NULL || page_buffer == NULL || page_id >= pager->total_pages ||
      page_id > (uint64_t)INT64_MAX / PAGE_SIZE){
    return -1;
  }

  off_t offset = page_id * PAGE_SIZE;
  size_t total_read = 0;
  while (total_read < PAGE_SIZE){
    ssize_t bytes_read = pread(pager->file_fd, (uint8_t *)page_buffer + total_read,
                               PAGE_SIZE - total_read, offset + (off_t)total_read);
    if (bytes_read < 0 && errno == EINTR) continue;
    if (bytes_read <= 0){
      if (bytes_read < 0) perror("Pager: Critical read error inside pread.");
      return -1;
    }
    total_read += (size_t)bytes_read;
  }
  return 0;
}

int pager_write_page(pager_t *pager, uint64_t page_id, const void *page_buffer){
  if (pager == NULL || page_buffer == NULL || page_id > (uint64_t)INT64_MAX / PAGE_SIZE ||
      page_id == UINT64_MAX){
    return -1;
  }
  off_t offset = page_id * PAGE_SIZE;
  size_t total_written = 0;
  while (total_written < PAGE_SIZE){
    ssize_t bytes_written = pwrite(pager->file_fd, (const uint8_t *)page_buffer + total_written,
                                   PAGE_SIZE - total_written, offset + (off_t)total_written);
    if (bytes_written < 0 && errno == EINTR) continue;
    if (bytes_written <= 0){
      if (bytes_written < 0) perror("Pager: Critical write error inside pwrite.");
      return -1;
    }
    total_written += (size_t)bytes_written;
  }
  if (page_id >= pager->total_pages){
    pager->total_pages = page_id + 1;
  }
  return 0;
}

int pager_sync(pager_t *pager){
  if (pager == NULL || fsync(pager->file_fd)<0){
    perror("Pager: OS flush sync failure");
    return -1;
  }
  return 0;
}

int pager_close(pager_t *pager){
  int result = 0;
  if (pager){
    if (pager_sync(pager) < 0) result = -1;
    if (close(pager->file_fd) < 0) result = -1;
    free(pager);
  }
  return result;
}
