#include "shared/backend.h"
#include "wire.h"

#include <assert.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#if defined(__linux__) || (defined(__aarch64__) && defined(__APPLE__))

#define TEST_MEM_SIZE 0x10000u
#define TEST_DESC_BASE (ANT_HVF_GUEST_BASE + 0x1000u)
#define TEST_REQ_BASE (ANT_HVF_GUEST_BASE + 0x2000u)
#define TEST_DATA_BASE (ANT_HVF_GUEST_BASE + 0x3000u)
#define TEST_STATUS_BASE (ANT_HVF_GUEST_BASE + 0x5000u)

static void test_store_desc(unsigned char *mem,
                            unsigned index,
                            uint64_t addr,
                            uint32_t len,
                            uint16_t flags,
                            uint16_t next) {
  unsigned char *desc = mem + 0x1000u + index * 16u;
  ant_hvf_store64(desc, addr);
  ant_hvf_store32(desc + 8, len);
  ant_hvf_store16(desc + 12, flags);
  ant_hvf_store16(desc + 14, next);
}

static void test_store_req(unsigned char *mem, uint32_t type, uint64_t sector) {
  unsigned char *req = mem + 0x2000u;
  ant_hvf_store32(req, type);
  ant_hvf_store32(req + 4, 0);
  ant_hvf_store64(req + 8, sector);
}

static int test_open_image(ant_hvf_vm_t *vm, const void *image, size_t len) {
  char path[] = "/tmp/ant-blk.XXXXXX";
  int fd = mkstemp(path);
  assert(fd >= 0);
  assert(image ? write(fd, image, len) == (ssize_t)len : ftruncate(fd, (off_t)len) == 0);
  assert(fchmod(fd, 0400) == 0);
  assert(ant_disk_open(path, &vm->disk) == 0);
  unlink(path);
  return fd;
}

static int test_vm_init(ant_hvf_vm_t *vm, unsigned char *mem, const void *image) {
  memset(vm, 0, sizeof(*vm));
  vm->host_mem = mem;
  vm->mem_size = TEST_MEM_SIZE;
  return test_open_image(vm, image, 4096);
}

static void test_vm_free(ant_hvf_vm_t *vm, int fd) {
  ant_disk_close(vm->disk);
  ant_devices_free(vm->devices);
  close(fd);
}

static void test_assert_image_empty(int fd) {
  static const unsigned char zeros[4096];
  unsigned char out[4096];
  assert(pread(fd, out, sizeof(out), 0) == (ssize_t)sizeof(out));
  assert(memcmp(out, zeros, sizeof(out)) == 0);
}

static void test_reset_mem(unsigned char *mem) {
  memset(mem, 0, TEST_MEM_SIZE);
}

static void test_config(void) {
  ant_hvf_vm_t vm;
  memset(&vm, 0, sizeof(vm));
  int fd = test_open_image(&vm, NULL, 123 * 512 + 100);

  unsigned char cfg[ANT_VIRTIO_BLK_CONFIG_LEN];
  memset(cfg, 0, sizeof(cfg));
  ant_hvf_virtio_blk_config(&vm, cfg, sizeof(cfg));
  assert(ant_hvf_load64(cfg) == 123);
  assert(ant_hvf_load32(cfg + 12) == ANT_VIRTIO_BLK_SEG_MAX);
  assert(ant_hvf_load32(cfg + 20) == ANT_VIRTIO_BLK_SECTOR_SIZE);
  test_vm_free(&vm, fd);

  assert(ant_disk_open("/nonexistent/image", &vm.disk) == -ENOENT);
}

static void test_read_request(void) {
  unsigned char mem[TEST_MEM_SIZE];
  test_reset_mem(mem);

  unsigned char image[4096];
  for (size_t i = 0; i < sizeof(image); i++) image[i] = (unsigned char)(i & 0xffu);

  ant_hvf_vm_t vm;
  int fd = test_vm_init(&vm, mem, image);
  test_store_req(mem, ANT_VIRTIO_BLK_T_IN, 2);
  test_store_desc(mem, 0, TEST_REQ_BASE, 16, ANT_VRING_DESC_F_NEXT, 1);
  test_store_desc(mem, 1, TEST_DATA_BASE, 512, ANT_VRING_DESC_F_NEXT | ANT_VRING_DESC_F_WRITE, 2);
  test_store_desc(mem, 2, TEST_STATUS_BASE, 1, ANT_VRING_DESC_F_WRITE, 0);

  uint32_t used_len = 0;
  assert(ant_hvf_virtio_blk_request(&vm, TEST_DESC_BASE, 8, 0, &used_len) == 0);
  assert(used_len == 513);
  assert(mem[0x5000] == ANT_VIRTIO_BLK_S_OK);
  assert(memcmp(mem + 0x3000, image + 1024, 512) == 0);
  test_vm_free(&vm, fd);
}

static void test_write_request(void) {
  unsigned char mem[TEST_MEM_SIZE];
  test_reset_mem(mem);

  for (unsigned i = 0; i < 512; i++) mem[0x3000u + i] = (unsigned char)(0xa0u + (i & 0x1fu));

  ant_hvf_vm_t vm;
  int fd = test_vm_init(&vm, mem, NULL);
  test_store_req(mem, ANT_VIRTIO_BLK_T_OUT, 3);
  test_store_desc(mem, 0, TEST_REQ_BASE, 16, ANT_VRING_DESC_F_NEXT, 1);
  test_store_desc(mem, 1, TEST_DATA_BASE, 512, ANT_VRING_DESC_F_NEXT, 2);
  test_store_desc(mem, 2, TEST_STATUS_BASE, 1, ANT_VRING_DESC_F_WRITE, 0);

  uint32_t used_len = 0;
  assert(ant_hvf_virtio_blk_request(&vm, TEST_DESC_BASE, 8, 0, &used_len) == 0);
  assert(used_len == 1);
  assert(mem[0x5000] == ANT_VIRTIO_BLK_S_OK);
  test_assert_image_empty(fd);

  unsigned char expected[512];
  memcpy(expected, mem + 0x3000, sizeof(expected));
  memset(mem + 0x3000, 0, sizeof(expected));
  test_store_req(mem, ANT_VIRTIO_BLK_T_IN, 3);
  test_store_desc(mem, 1, TEST_DATA_BASE, 512, ANT_VRING_DESC_F_NEXT | ANT_VRING_DESC_F_WRITE, 2);
  assert(ant_hvf_virtio_blk_request(&vm, TEST_DESC_BASE, 8, 0, &used_len) == 0);
  assert(mem[0x5000] == ANT_VIRTIO_BLK_S_OK);
  assert(memcmp(expected, mem + 0x3000, sizeof(expected)) == 0);

  test_assert_image_empty(fd);
  test_vm_free(&vm, fd);
}

static void test_flush_request(void) {
  unsigned char mem[TEST_MEM_SIZE];
  test_reset_mem(mem);

  ant_hvf_vm_t vm;
  int fd = test_vm_init(&vm, mem, NULL);
  test_store_req(mem, ANT_VIRTIO_BLK_T_FLUSH, 0);
  test_store_desc(mem, 0, TEST_REQ_BASE, 16, ANT_VRING_DESC_F_NEXT, 1);
  test_store_desc(mem, 1, TEST_STATUS_BASE, 1, ANT_VRING_DESC_F_WRITE, 0);

  uint32_t used_len = 0;
  assert(ant_hvf_virtio_blk_request(&vm, TEST_DESC_BASE, 8, 0, &used_len) == 0);
  assert(used_len == 1);
  assert(mem[0x5000] == ANT_VIRTIO_BLK_S_OK);
  test_vm_free(&vm, fd);
}

static void test_unsupported_request(void) {
  unsigned char mem[TEST_MEM_SIZE];
  test_reset_mem(mem);

  ant_hvf_vm_t vm;
  int fd = test_vm_init(&vm, mem, NULL);
  test_store_req(mem, 99, 0);
  test_store_desc(mem, 0, TEST_REQ_BASE, 16, ANT_VRING_DESC_F_NEXT, 1);
  test_store_desc(mem, 1, TEST_STATUS_BASE, 1, ANT_VRING_DESC_F_WRITE, 0);

  uint32_t used_len = 0;
  assert(ant_hvf_virtio_blk_request(&vm, TEST_DESC_BASE, 8, 0, &used_len) == 0);
  assert(used_len == 1);
  assert(mem[0x5000] == ANT_VIRTIO_BLK_S_UNSUPP);
  test_vm_free(&vm, fd);
}

static void test_bad_read_direction(void) {
  unsigned char mem[TEST_MEM_SIZE];
  test_reset_mem(mem);

  ant_hvf_vm_t vm;
  int fd = test_vm_init(&vm, mem, NULL);
  test_store_req(mem, ANT_VIRTIO_BLK_T_IN, 0);
  test_store_desc(mem, 0, TEST_REQ_BASE, 16, ANT_VRING_DESC_F_NEXT, 1);
  test_store_desc(mem, 1, TEST_DATA_BASE, 512, ANT_VRING_DESC_F_NEXT, 2);
  test_store_desc(mem, 2, TEST_STATUS_BASE, 1, ANT_VRING_DESC_F_WRITE, 0);

  uint32_t used_len = 0;
  assert(ant_hvf_virtio_blk_request(&vm, TEST_DESC_BASE, 8, 0, &used_len) == 0);
  assert(mem[0x5000] == ANT_VIRTIO_BLK_S_IOERR);
  test_vm_free(&vm, fd);
}

static void test_out_of_bounds_read(void) {
  unsigned char mem[TEST_MEM_SIZE];
  test_reset_mem(mem);

  ant_hvf_vm_t vm;
  int fd = test_vm_init(&vm, mem, NULL);
  test_store_req(mem, ANT_VIRTIO_BLK_T_IN, 8);
  test_store_desc(mem, 0, TEST_REQ_BASE, 16, ANT_VRING_DESC_F_NEXT, 1);
  test_store_desc(mem, 1, TEST_DATA_BASE, 512, ANT_VRING_DESC_F_NEXT | ANT_VRING_DESC_F_WRITE, 2);
  test_store_desc(mem, 2, TEST_STATUS_BASE, 1, ANT_VRING_DESC_F_WRITE, 0);

  uint32_t used_len = 0;
  assert(ant_hvf_virtio_blk_request(&vm, TEST_DESC_BASE, 8, 0, &used_len) == 0);
  assert(mem[0x5000] == ANT_VIRTIO_BLK_S_IOERR);
  test_vm_free(&vm, fd);
}

static void test_queued_write(void) {
  unsigned char mem[TEST_MEM_SIZE];
  test_reset_mem(mem);
  memset(mem + 0x3000, 0xee, 512);

  ant_hvf_vm_t vm;
  int fd = test_vm_init(&vm, mem, NULL);
  ant_hvf_virtio_device_t *dev = ant_devices_add_block(ant_hvf_devices(&vm), ANT_HVF_VIRTIO_BLK_SLOT, ANT_HVF_VIRTIO_BLK_BAR);
  test_store_req(mem, ANT_VIRTIO_BLK_T_OUT, 3);
  test_store_desc(mem, 0, TEST_REQ_BASE, 16, ANT_VRING_DESC_F_NEXT, 1);
  test_store_desc(mem, 1, TEST_DATA_BASE, 512, ANT_VRING_DESC_F_NEXT, 2);
  test_store_desc(mem, 2, TEST_STATUS_BASE, 1, ANT_VRING_DESC_F_WRITE, 0);
  ant_hvf_store16(mem + 0x6002, 1);
  mem[0x5000] = 0xaa;

  ant_hvf_virtio_common_write(&vm, dev, 32, 8, TEST_DESC_BASE);
  ant_hvf_virtio_common_write(&vm, dev, 40, 8, ANT_HVF_GUEST_BASE + 0x6000u);
  ant_hvf_virtio_common_write(&vm, dev, 48, 8, ANT_HVF_GUEST_BASE + 0x7000u);
  ant_hvf_virtio_common_write(&vm, dev, 28, 2, 1);
  ant_hvf_virtio_common_write(&vm, dev, 0x100, 2, 0);

  assert(ant_hvf_load16(mem + 0x7002) == 1);
  assert(mem[0x5000] == ANT_VIRTIO_BLK_S_OK);
  test_assert_image_empty(fd);
  test_vm_free(&vm, fd);
}

int main(void) {
  test_config();
  test_read_request();
  test_write_request();
  test_flush_request();
  test_unsupported_request();
  test_bad_read_direction();
  test_out_of_bounds_read();
  test_queued_write();
  return 0;
}

#else

int main(void) {
  return 0;
}

#endif
