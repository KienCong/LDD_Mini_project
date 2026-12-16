// SPDX-License-Identifier: GPL-2.0
/*
 * test_sbpipe.c - bo test cho driver sbpipe
 *
 *   ./test_sbpipe list          liet ke cac test
 *   ./test_sbpipe T03           chay mot test (ma thoat 0 = dat)
 *   ./test_sbpipe all           chay tat ca (khong gom stress)
 *
 * T13 (vong doi module): sudo ./run_tests.sh --only T13
 * Bien moi truong: SB_STRESS_SECS (mac dinh 60), SB_STRESS2_SECS (mac dinh 20)
 * Moi test in dong cuoi: "RESULT <id> PASS|FAIL: <tom tat>".
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <time.h>
#include <unistd.h>

#define DEV0 "/dev/sbpipe0"
#define DEV1 "/dev/sbpipe1"
#define ATOMIC_MAX 64

/* con tro user khong hop le (volatile de gcc khong canh bao) */
static void *volatile BAD_PTR_VAR = (void *)1;
#define BAD_PTR BAD_PTR_VAR

static size_t CAP;                 /* doc tu /sys/module/sbpipe/parameters/capacity */
static int g_fail;                 /* so kiem tra that bai cua test hien tai */
static char g_note[256];           /* tom tat ket qua */

#define CHECK(cond, ...)                                                    \
	do {                                                                \
		if (!(cond)) {                                              \
			printf("  [FAIL] dong %d: ", __LINE__);                \
			printf(__VA_ARGS__);                                \
			printf("\n");                                       \
			g_fail++;                                           \
		}                                                           \
	} while (0)

static void note(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(g_note, sizeof(g_note), fmt, ap);
	va_end(ap);
}

static void msleep(int ms)
{
	struct timespec ts = { ms / 1000, (ms % 1000) * 1000000L };

	nanosleep(&ts, NULL);
}

static double now_s(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec / 1e9;
}

static int open_dev(const char *path, int flags)
{
	int fd = open(path, flags);

	if (fd < 0) {
		printf("  [FAIL] open(%s): %s\n", path, strerror(errno));
		g_fail++;
	}
	return fd;
}

static void set_nonblock(int fd, int on)
{
	int fl = fcntl(fd, F_GETFL);

	fcntl(fd, F_SETFL, on ? (fl | O_NONBLOCK) : (fl & ~O_NONBLOCK));
}

/* byte thu pos cua luong du lieu thu nghiem */
static inline uint8_t pat(size_t pos)
{
	return (uint8_t)(pos % 251);
}

static void fill_pat(uint8_t *b, size_t pos, size_t n)
{
	for (size_t i = 0; i < n; i++)
		b[i] = pat(pos + i);
}

/* kiem tra b[0..n) khop luong mau bat dau tu pos; tra ve so byte sai */
static size_t cmp_pat(const uint8_t *b, size_t pos, size_t n)
{
	size_t bad = 0;

	for (size_t i = 0; i < n; i++)
		bad += (b[i] != pat(pos + i));
	return bad;
}

/* doc het (fd khong chan) vao out; tra ve tong so byte */
static size_t drain(int fd, uint8_t *out, size_t outsz)
{
	size_t total = 0;
	uint8_t tmp[512];

	set_nonblock(fd, 1);
	for (;;) {
		ssize_t n = read(fd, tmp, sizeof(tmp));

		if (n <= 0)
			break;
		if (out && total + n <= outsz)
			memcpy(out + total, tmp, n);
		total += n;
	}
	return total;
}

/* ghi n byte mau tu pos bang write(): fd khong chan, tra ve so byte da ghi */
static size_t fill_nb(int wfd, size_t pos, size_t n)
{
	uint8_t *b = malloc(n);
	size_t done = 0;

	fill_pat(b, pos, n);
	set_nonblock(wfd, 1);
	while (done < n) {
		ssize_t r = write(wfd, b + done, n - done);

		if (r <= 0)
			break;
		done += r;
	}
	free(b);
	return done;
}

/* ---------------- luong nen cho read/write/poll chan ---------------- */
struct bg {
	pthread_t th;
	int fd;
	void *buf;
	size_t len;
	int events, timeout;
	ssize_t ret;
	int err;
	double elapsed;
	atomic_int done;
	int kind;                  /* 0 read, 1 write, 2 poll */
};

static void *bg_main(void *p)
{
	struct bg *b = p;
	double t0 = now_s();

	errno = 0;
	if (b->kind == 0) {
		b->ret = read(b->fd, b->buf, b->len);
	} else if (b->kind == 1) {
		b->ret = write(b->fd, b->buf, b->len);
	} else {
		struct pollfd pf = { b->fd, b->events, 0 };

		b->ret = poll(&pf, 1, b->timeout);
		b->err = pf.revents;
		b->elapsed = now_s() - t0;
		atomic_store(&b->done, 1);
		return NULL;
	}
	b->err = (b->ret < 0) ? errno : 0;
	b->elapsed = now_s() - t0;
	atomic_store(&b->done, 1);
	return NULL;
}

static void bg_start(struct bg *b, int kind, int fd, void *buf, size_t len)
{
	memset(b, 0, sizeof(*b));
	b->kind = kind;
	b->fd = fd;
	b->buf = buf;
	b->len = len;
	pthread_create(&b->th, NULL, bg_main, b);
}

static void bg_start_poll(struct bg *b, int fd, int events, int timeout)
{
	memset(b, 0, sizeof(*b));
	b->kind = 2;
	b->fd = fd;
	b->events = events;
	b->timeout = timeout;
	pthread_create(&b->th, NULL, bg_main, b);
}

/* cho toi da ms; 1 neu da xong */
static int bg_wait(struct bg *b, int ms)
{
	for (int i = 0; i < ms / 5 + 1; i++) {
		if (atomic_load(&b->done))
			return 1;
		msleep(5);
	}
	return atomic_load(&b->done);
}

static int bg_done(struct bg *b)
{
	return atomic_load(&b->done);
}

/* ======================================================================= */
/* T01  thiet bi, ESPIPE                                                    */
static void t01(void)
{
	struct stat st0, st1;
	char c;
	int f0 = open_dev(DEV0, O_RDWR), f1 = open_dev(DEV1, O_RDWR);

	if (f0 < 0 || f1 < 0)
		return;
	CHECK(fstat(f0, &st0) == 0 && S_ISCHR(st0.st_mode), "sbpipe0 khong phai char device");
	CHECK(fstat(f1, &st1) == 0 && S_ISCHR(st1.st_mode), "sbpipe1 khong phai char device");
	CHECK(major(st0.st_rdev) == major(st1.st_rdev), "major khac nhau");
	CHECK(minor(st0.st_rdev) != minor(st1.st_rdev), "minor trung nhau");
	CHECK(access("/sys/class/sbpipe/sbpipe0/dev", R_OK) == 0, "thieu /sys/class/sbpipe/sbpipe0");
	CHECK(access("/sys/class/sbpipe/sbpipe1/dev", R_OK) == 0, "thieu /sys/class/sbpipe/sbpipe1");

	errno = 0;
	CHECK(lseek(f0, 0, SEEK_SET) == -1 && errno == ESPIPE, "lseek(SEEK_SET) phai ESPIPE (errno=%d)", errno);
	errno = 0;
	CHECK(lseek(f0, 0, SEEK_CUR) == -1 && errno == ESPIPE, "lseek(SEEK_CUR) phai ESPIPE");
	errno = 0;
	CHECK(lseek(f0, 0, SEEK_END) == -1 && errno == ESPIPE, "lseek(SEEK_END) phai ESPIPE");
	errno = 0;
	CHECK(pread(f0, &c, 1, 0) == -1 && errno == ESPIPE, "pread phai ESPIPE (errno=%d)", errno);
	close(f0);
	close(f1);
	note("2 char device, major chung, lseek/pread -> ESPIPE");
}

/* T02  hai thiet bi doc lap */
static void t02(void)
{
	int w0 = open_dev(DEV0, O_WRONLY), r0 = open_dev(DEV0, O_RDONLY);
	int w1 = open_dev(DEV1, O_WRONLY), r1 = open_dev(DEV1, O_RDONLY);
	char buf[16] = { 0 };
	struct bg b;

	if (w0 < 0 || r0 < 0 || w1 < 0 || r1 < 0)
		return;
	CHECK(write(w0, "AAAA", 4) == 4, "write sbpipe0");
	set_nonblock(r1, 1);
	errno = 0;
	CHECK(read(r1, buf, sizeof(buf)) == -1 && errno == EAGAIN, "sbpipe1 khong duoc thay du lieu cua sbpipe0");
	fill_nb(w0, 100, CAP - 4);                    /* day sbpipe0 */
	set_nonblock(w1, 1);
	CHECK(write(w1, "BBBB", 4) == 4, "sbpipe1 van phai ghi duoc khi sbpipe0 day");

	/* wait queue rieng: ghi vao dev1 khong danh thuc reader cua dev0 */
	drain(r0, NULL, 0);
	set_nonblock(r0, 0);
	bg_start(&b, 0, r0, buf, sizeof(buf));
	msleep(200);
	CHECK(write(w1, "C", 1) == 1, "write sbpipe1");
	msleep(300);
	CHECK(!bg_done(&b), "reader cua sbpipe0 bi danh thuc boi ghi vao sbpipe1");
	CHECK(write(w0, "Z", 1) == 1, "write sbpipe0");
	CHECK(bg_wait(&b, 2000) && b.ret == 1 && buf[0] == 'Z', "reader sbpipe0 khong nhan 'Z' (ret=%zd)", b.ret);
	close(w0); close(r0); close(w1); close(r1);
	note("trang thai + wait queue moi thiet bi doc lap");
}

/* T03  read: dung thu tu, xoa khoi buffer */
static void t03(void)
{
	int w = open_dev(DEV0, O_WRONLY), r = open_dev(DEV0, O_RDONLY);
	uint8_t src[1000], dst[1000];

	if (w < 0 || r < 0)
		return;
	size_t n = CAP < 1000 ? CAP : 1000;

	fill_pat(src, 0, n);
	CHECK((size_t)write(w, src, n) == n, "write %zu", n);
	set_nonblock(w, 1);
	/* doc 3 byte truoc: dung byte cu nhat */
	ssize_t a = read(r, dst, 3);

	CHECK(a == 3 && cmp_pat(dst, 0, 3) == 0, "3 byte dau sai (ret=%zd)", a);
	/* doc yeu cau lon hon so byte con lai: chi tra ve phan con lai */
	ssize_t b = read(r, dst, sizeof(dst));

	CHECK(b == (ssize_t)(n - 3), "doc phai tra ve %zu byte, duoc %zd", n - 3, b);
	CHECK(b > 0 && cmp_pat(dst, 3, b) == 0, "du lieu sai thu tu");
	/* da bi xoa: doc tiep -> EAGAIN (writer van mo) */
	set_nonblock(r, 1);
	errno = 0;
	CHECK(read(r, dst, 1) == -1 && errno == EAGAIN, "byte da doc van con trong buffer");
	/* len = 0 */
	CHECK(read(r, dst, 0) == 0, "read(len=0) phai tra ve 0");
	CHECK(write(w, dst, 0) == 0, "write(len=0) phai tra ve 0");
	close(w); close(r);
	note("doc dung thu tu FIFO, tra ve toi da yeu cau, byte doc xong bi xoa");
}

/* T04  read ngu khi rong, writer van mo; reader ngu khong chan writer */
static void t04(void)
{
	int w = open_dev(DEV0, O_WRONLY), r = open_dev(DEV0, O_RDONLY);
	char buf[64] = { 0 }, msg[] = "hello";
	struct bg rd, wr;

	if (w < 0 || r < 0)
		return;
	bg_start(&rd, 0, r, buf, sizeof(buf));
	msleep(300);
	CHECK(!bg_done(&rd), "read tra ve khi buffer rong (ret=%zd)", rd.ret);
	/* ghi tu luong khac de phat hien deadlock (ngu khi giu lock) */
	bg_start(&wr, 1, w, msg, 5);
	CHECK(bg_wait(&wr, 2000), "write bi chan trong khi reader ngu (ngu khi giu lock?)");
	CHECK(bg_wait(&rd, 2000), "reader khong duoc danh thuc sau khi co du lieu");
	if (bg_done(&rd))
		CHECK(rd.ret == 5 && memcmp(buf, "hello", 5) == 0, "du lieu doc duoc sai (ret=%zd)", rd.ret);
	close(w); close(r);
	note("reader ngu den khi co du lieu, writer khong bi chan boi reader ngu");
}

/* T05  EOF khi khong con writer */
static void t05(void)
{
	char buf[16];
	struct bg b;
	int r, w;

	/* (a) khong co writer, buffer rong -> 0 ngay */
	r = open_dev(DEV0, O_RDONLY);
	if (r < 0)
		return;
	bg_start(&b, 0, r, buf, sizeof(buf));
	CHECK(bg_wait(&b, 1000) && b.ret == 0, "khong co writer: read phai tra ve 0 ngay (ret=%zd)", b.ret);
	close(r);

	/* (b) co du lieu, writer da dong: doc het roi moi EOF */
	w = open_dev(DEV0, O_WRONLY);
	r = open_dev(DEV0, O_RDONLY);
	if (w < 0 || r < 0)
		return;
	CHECK(write(w, "xyz", 3) == 3, "write");
	close(w);
	CHECK(read(r, buf, sizeof(buf)) == 3 && memcmp(buf, "xyz", 3) == 0, "phai doc het du lieu truoc");
	bg_start(&b, 0, r, buf, sizeof(buf));
	CHECK(bg_wait(&b, 1000) && b.ret == 0, "het du lieu + het writer: phai tra ve 0");
	close(r);

	/* (c) reader dang ngu, writer cuoi dong -> reader duoc danh thuc va nhan 0 */
	w = open_dev(DEV0, O_WRONLY);
	r = open_dev(DEV0, O_RDONLY);
	if (w < 0 || r < 0)
		return;
	bg_start(&b, 0, r, buf, sizeof(buf));
	msleep(300);
	CHECK(!bg_done(&b), "reader khong ngu khi con writer");
	close(w);
	CHECK(bg_wait(&b, 2000) && b.ret == 0, "reader khong duoc danh thuc khi writer cuoi dong (ret=%zd)", b.ret);
	close(r);
	note("het file dung luc: khong writer -> 0; writer cuoi dong danh thuc reader");
}

/* T06  write > 64 byte khi con it cho: luu nhieu nhat co the */
static void t06(void)
{
	int w = open_dev(DEV0, O_WRONLY), r = open_dev(DEV0, O_RDONLY);
	uint8_t big[300], *all;
	size_t total;

	if (w < 0 || r < 0)
		return;
	CHECK(fill_nb(w, 0, CAP - 10) == CAP - 10, "khong ghi duoc CAP-10 byte");
	fill_pat(big, CAP - 10, sizeof(big));
	ssize_t n = write(w, big, 100);

	CHECK(n == 10, "write(100) khi con 10 cho phai tra ve 10 (ret=%zd)", n);
	errno = 0;
	CHECK(write(w, big, 100) == -1 && errno == EAGAIN, "buffer day: write nonblock phai EAGAIN");
	all = malloc(CAP + 16);
	total = drain(r, all, CAP + 16);
	CHECK(total == CAP, "tong byte trong buffer phai la %zu, duoc %zu", CAP, total);
	CHECK(total == CAP && cmp_pat(all, 0, CAP) == 0, "noi dung buffer sai");
	free(all);
	close(w); close(r);
	note("write(100) khi con 10 cho -> 10 byte, noi dung dung");
}

/* T07  write ngu khi day, duoc danh thuc khi reader giai phong cho */
static void t07(void)
{
	int w = open_dev(DEV0, O_WRONLY), r = open_dev(DEV0, O_RDONLY);
	uint8_t big[100], rd[2 * 4096 + 200];
	struct bg wr;

	if (w < 0 || r < 0)
		return;
	CHECK(fill_nb(w, 0, CAP) == CAP, "khong lap day buffer");
	set_nonblock(w, 0);
	fill_pat(big, CAP, sizeof(big));
	bg_start(&wr, 1, w, big, sizeof(big));
	msleep(300);
	CHECK(!bg_done(&wr), "write tra ve khi buffer day (ret=%zd)", wr.ret);

	size_t freed = CAP / 2 < 200 ? CAP / 2 : 200;
	set_nonblock(r, 0);
	CHECK((size_t)read(r, rd, freed) == freed, "doc %zu byte", freed);
	CHECK(bg_wait(&wr, 2000), "writer khong duoc danh thuc sau khi reader giai phong cho");
	if (bg_done(&wr)) {
		size_t exp = freed < sizeof(big) ? freed : sizeof(big);

		CHECK((size_t)wr.ret == exp, "write phai tra ve %zu, duoc %zd", exp, wr.ret);
	}
	size_t tot = drain(r, rd + freed, sizeof(rd) - freed) + freed;

	CHECK(tot == CAP + (size_t)(wr.ret > 0 ? wr.ret : 0), "tong byte doc %zu", tot);
	CHECK(cmp_pat(rd, 0, freed) == 0 && cmp_pat(rd + freed, freed, tot - freed) == 0,
	      "noi dung sai thu tu sau khi writer duoc danh thuc");
	close(w); close(r);
	note("writer ngu khi day, tho day khi co cho, du lieu khong mat");
}

/* T08  write <= 64 byte: toan ven hoac cho / EAGAIN, khong ghi mot phan */
static void t08(void)
{
	int w = open_dev(DEV0, O_WRONLY), r = open_dev(DEV0, O_RDONLY);
	uint8_t buf[ATOMIC_MAX], rd[ATOMIC_MAX];
	struct bg wr;

	if (w < 0 || r < 0)
		return;
	/* (a) nonblock: con 10 cho, ghi 20 -> EAGAIN va khong luu byte nao */
	CHECK(fill_nb(w, 0, CAP - 10) == CAP - 10, "lap buffer");
	fill_pat(buf, 0, 20);
	errno = 0;
	CHECK(write(w, buf, 20) == -1 && errno == EAGAIN, "write(20) khi con 10 cho phai EAGAIN (khong ghi mot phan)");
	CHECK(write(w, buf, 10) == 10, "write(10) khi con 10 cho phai tra ve 10");
	size_t tot = drain(r, NULL, 0);

	CHECK(tot == CAP, "buffer phai co dung %zu byte (khong co byte cua write bi tu choi), duoc %zu", CAP, tot);

	/* (b) chan: day buffer, writer ghi 50 byte phai cho du 50 cho trong */
	CHECK(fill_nb(w, 0, CAP) == CAP, "day buffer");
	set_nonblock(w, 0);
	set_nonblock(r, 0);
	fill_pat(buf, 0, 50);
	bg_start(&wr, 1, w, buf, 50);
	msleep(200);
	CHECK((size_t)read(r, rd, 10) == 10, "read 10");
	msleep(300);
	CHECK(!bg_done(&wr), "write(50) tra ve khi moi co 10 cho trong (ghi mot phan/xen ke)");
	CHECK((size_t)read(r, rd, 40) == 40, "read 40");
	CHECK(bg_wait(&wr, 2000) && wr.ret == 50, "write(50) phai tra ve 50 khi du cho (ret=%zd)", wr.ret);
	drain(r, NULL, 0);

	/* (c) dung 64 byte */
	set_nonblock(w, 1);
	fill_pat(buf, 0, 64);
	CHECK(write(w, buf, 64) == 64, "write(64) vao buffer rong phai tra ve 64");
	CHECK(read(r, rd, 64) == 64 && memcmp(rd, buf, 64) == 0, "doc lai 64 byte");
	close(w); close(r);
	note("write<=64: tron ven hoac cho/EAGAIN, khong ghi mot phan");
}

/* T09  O_NONBLOCK -> EAGAIN */
static void t09(void)
{
	int w = open_dev(DEV0, O_WRONLY), r = open_dev(DEV0, O_RDONLY);
	uint8_t buf[2048];

	if (w < 0 || r < 0)
		return;
	set_nonblock(r, 1);
	set_nonblock(w, 1);
	errno = 0;
	CHECK(read(r, buf, 10) == -1 && errno == EAGAIN, "read nonblock tren buffer rong phai EAGAIN");
	CHECK(fill_nb(w, 0, CAP) == CAP, "day buffer");
	errno = 0;
	CHECK(write(w, buf, 1) == -1 && errno == EAGAIN, "write(1) nonblock khi day phai EAGAIN");
	errno = 0;
	CHECK(write(w, buf, 64) == -1 && errno == EAGAIN, "write(64) nonblock khi day phai EAGAIN");
	errno = 0;
	CHECK(write(w, buf, 1000) == -1 && errno == EAGAIN, "write(1000) nonblock khi day phai EAGAIN");
	CHECK(read(r, buf, 1) == 1, "read 1");
	CHECK(write(w, buf, 1000) == 1, "write(1000) khi con 1 cho phai tra ve 1");
	close(w); close(r);
	note("O_NONBLOCK: read rong / write day -> EAGAIN");
}

/* T10  tin hieu: -ERESTARTSYS */
static void sig_nop(int s)
{
	(void)s;
}

static void set_sig(int restart)
{
	struct sigaction sa;

	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = sig_nop;
	sa.sa_flags = restart ? SA_RESTART : 0;
	sigemptyset(&sa.sa_mask);
	sigaction(SIGUSR1, &sa, NULL);
}

static void t10(void)
{
	int w = open_dev(DEV0, O_WRONLY), r = open_dev(DEV0, O_RDONLY);
	char buf[300] = "";
	struct bg b;

	if (w < 0 || r < 0)
		return;
	/* (a) read ngu + tin hieu, khong SA_RESTART -> EINTR */
	set_sig(0);
	bg_start(&b, 0, r, buf, 16);
	msleep(300);
	pthread_kill(b.th, SIGUSR1);
	CHECK(bg_wait(&b, 2000) && b.ret == -1 && b.err == EINTR, "read bi ngat phai tra ve EINTR (ret=%zd err=%d)", b.ret, b.err);
	pthread_join(b.th, NULL);

	/* (b) SA_RESTART: nho -ERESTARTSYS ma lenh duoc tu dong chay lai */
	set_sig(1);
	bg_start(&b, 0, r, buf, 16);
	msleep(300);
	pthread_kill(b.th, SIGUSR1);
	msleep(300);
	CHECK(!bg_done(&b), "SA_RESTART: read phai tiep tuc ngu (kernel phai tra -ERESTARTSYS, khong phai -EINTR)");
	CHECK(write(w, "Q", 1) == 1, "write");
	CHECK(bg_wait(&b, 2000) && b.ret == 1 && buf[0] == 'Q', "reader duoc restart phai nhan 'Q'");
	pthread_join(b.th, NULL);

	/* (c) write ngu (buffer day) + tin hieu */
	CHECK(fill_nb(w, 0, CAP) == CAP, "day buffer");
	set_nonblock(w, 0);
	set_sig(0);
	bg_start(&b, 1, w, buf, 100);
	msleep(300);
	pthread_kill(b.th, SIGUSR1);
	CHECK(bg_wait(&b, 2000) && b.ret == -1 && b.err == EINTR, "write bi ngat phai tra ve EINTR (ret=%zd err=%d)", b.ret, b.err);
	pthread_join(b.th, NULL);

	/* (d) write + SA_RESTART */
	set_sig(1);
	bg_start(&b, 1, w, buf, 100);
	msleep(300);
	pthread_kill(b.th, SIGUSR1);
	msleep(300);
	CHECK(!bg_done(&b), "SA_RESTART: write phai tiep tuc ngu");
	set_nonblock(r, 0);
	CHECK(read(r, buf + 100, 150) == 150, "read giai phong cho");
	CHECK(bg_wait(&b, 2000) && b.ret > 0, "writer duoc restart phai hoan thanh (ret=%zd)", b.ret);
	pthread_join(b.th, NULL);
	close(w); close(r);
	note("tin hieu khi ngu: EINTR (khong SA_RESTART) va tu chay lai (SA_RESTART) cho read & write");
}

/* T11  con tro user khong hop le -> EFAULT, buffer khong doi */
static void t11(void)
{
	int w = open_dev(DEV0, O_WRONLY), r = open_dev(DEV0, O_RDONLY);
	long pg = sysconf(_SC_PAGESIZE);
	uint8_t src[100], dst[200];
	uint8_t *m = mmap(NULL, 2 * pg, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

	if (w < 0 || r < 0 || m == MAP_FAILED)
		return;
	mprotect(m + pg, pg, PROT_NONE);
	uint8_t *edge = m + pg - 10;       /* chi 10 byte dau hop le */

	/* --- read --- */
	fill_pat(src, 0, 100);
	CHECK(write(w, src, 100) == 100, "write 100");
	errno = 0;
	CHECK(read(r, BAD_PTR, 50) == -1 && errno == EFAULT, "read con tro 0x1 phai EFAULT (errno=%d)", errno);
	errno = 0;
	CHECK(read(r, edge, 100) == -1 && errno == EFAULT, "read vat bien gioi trang phai EFAULT (errno=%d)", errno);
	set_nonblock(r, 1);
	ssize_t n = read(r, dst, sizeof(dst));

	CHECK(n == 100 && cmp_pat(dst, 0, 100) == 0, "buffer phai giu nguyen 100 byte sau EFAULT (n=%zd)", n);

	/* --- write --- */
	errno = 0;
	CHECK(write(w, BAD_PTR, 30) == -1 && errno == EFAULT, "write con tro 0x1 phai EFAULT (errno=%d)", errno);
	errno = 0;
	CHECK(write(w, edge, 30) == -1 && errno == EFAULT, "write<=64 vat bien gioi phai EFAULT (errno=%d)", errno);
	errno = 0;
	CHECK(write(w, edge, 100) == -1 && errno == EFAULT, "write>64 vat bien gioi phai EFAULT (errno=%d)", errno);
	errno = 0;
	CHECK(read(r, dst, 1) == -1 && errno == EAGAIN, "EFAULT khi write khong duoc de lai byte nao trong buffer");
	/* sau loi, driver van hoat dong dung */
	CHECK(write(w, "hello", 5) == 5, "write sau EFAULT");
	CHECK(read(r, dst, 5) == 5 && memcmp(dst, "hello", 5) == 0, "doc lai sau EFAULT");
	munmap(m, 2 * pg);
	close(w); close(r);
	note("EFAULT cho read/write (con tro sai, vat bien gioi trang), buffer khong doi");
}

/* T12  poll */
static short poll0(int fd, short ev, int to)
{
	struct pollfd pf = { fd, ev, 0 };

	if (poll(&pf, 1, to) < 0)
		return -1;
	return pf.revents;
}

static void t12(void)
{
	int w = open_dev(DEV0, O_WRONLY), r = open_dev(DEV0, O_RDONLY);
	uint8_t buf[64];
	struct bg b;

	if (w < 0 || r < 0)
		return;
	CHECK(!(poll0(r, POLLIN, 0) & POLLIN), "rong: khong duoc bao POLLIN");
	CHECK(poll0(w, POLLOUT, 0) & POLLOUT, "rong: phai bao POLLOUT");
	CHECK(write(w, "0123456789", 10) == 10, "write");
	CHECK(poll0(r, POLLIN, 0) & POLLIN, "co du lieu: phai bao POLLIN");
	CHECK(poll0(w, POLLOUT, 0) & POLLOUT, "con cho: phai bao POLLOUT");
	drain(r, NULL, 0);
	CHECK(!(poll0(r, POLLIN, 0) & POLLIN), "da doc het: khong duoc bao POLLIN");

	CHECK(fill_nb(w, 0, CAP) == CAP, "day buffer");
	CHECK(!(poll0(w, POLLOUT, 0) & POLLOUT), "day: khong duoc bao POLLOUT");
	CHECK(poll0(r, POLLIN, 0) & POLLIN, "day: phai bao POLLIN");
	CHECK(read(r, buf, 1) == 1, "read 1");
	CHECK(poll0(w, POLLOUT, 0) & POLLOUT, "da giai phong 1 byte: phai bao POLLOUT");

	/* poll cho: duoc danh thuc khi co du lieu */
	drain(r, NULL, 0);
	bg_start_poll(&b, r, POLLIN, 3000);
	msleep(300);
	CHECK(!bg_done(&b), "poll(POLLIN) tra ve som");
	CHECK(write(w, "x", 1) == 1, "write");
	CHECK(bg_wait(&b, 1500) && (b.err & POLLIN) && b.elapsed >= 0.2 && b.elapsed < 1.5,
	      "poll(POLLIN) phai duoc danh thuc (revents=%d, %.2fs)", b.err, b.elapsed);
	pthread_join(b.th, NULL);

	/* poll cho: duoc danh thuc khi co cho trong */
	drain(r, NULL, 0);
	CHECK(fill_nb(w, 0, CAP) == CAP, "day buffer");
	bg_start_poll(&b, w, POLLOUT, 3000);
	msleep(300);
	CHECK(!bg_done(&b), "poll(POLLOUT) tra ve som khi day");
	CHECK(read(r, buf, 1) == 1, "read 1");
	CHECK(bg_wait(&b, 1500) && (b.err & POLLOUT) && b.elapsed < 1.5,
	      "poll(POLLOUT) phai duoc danh thuc (revents=%d, %.2fs)", b.err, b.elapsed);
	pthread_join(b.th, NULL);

	/* writer cuoi dong + rong: poll khong bi treo (POLLHUP) */
	drain(r, NULL, 0);
	close(w);
	short ev = poll0(r, POLLIN, 1000);

	CHECK(ev > 0 && (ev & POLLHUP), "het file: poll phai bao POLLHUP (revents=%d)", ev);
	close(r);
	note("poll: POLLIN khi co du lieu, POLLOUT khi con cho, danh thuc dung luc");
}

/* ======================================================================= */
/* Stress: NW ghi + NR doc, du lieu tu kiem chung                           */
/*
 * Moi record cua writer w (0..3) dai L (1..64) byte: byte thu j = (w<<6)|j.
 * Quy tac tai reader, voi moi byte b[i] (i>=1) trong mot lan read():
 *   neu (b[i] & 63) != 0 thi b[i] == b[i-1] + 1   (khong xen ke / khong mat byte giua record)
 * Ngoai ra tong histogram 256 gia tri cua moi byte doc duoc phai bang histogram da ghi
 * (khong mat byte, khong doc hai lan, khong hong noi dung).
 */
#define NW 4
#define NR 4

struct stress {
	int mode;                          /* 0: chan, 1: nonblock + poll */
	int fdw[NW], fdr[NR];
	double secs;
	double t_end;
	uint64_t wh[NW][256], rh[NR][256];
	uint64_t wbytes[NW], rbytes[NR], wrec[NW];
	atomic_int errors;
	char first_err[NR + NW][160];
};

struct sarg { struct stress *s; int id; pthread_t th; };

static void s_err(struct stress *s, int slot, const char *fmt, ...)
{
	va_list ap;

	if (atomic_fetch_add(&s->errors, 1) < 8 && s->first_err[slot][0] == 0) {
		va_start(ap, fmt);
		vsnprintf(s->first_err[slot], sizeof(s->first_err[slot]), fmt, ap);
		va_end(ap);
	}
}

static void *s_writer(void *p)
{
	struct sarg *a = p;
	struct stress *s = a->s;
	int w = a->id, fd = s->fdw[w];
	uint64_t x = 0x9E3779B97F4A7C15ULL * (w + 1);
	uint8_t rec[ATOMIC_MAX];

	while (now_s() < s->t_end) {
		x ^= x << 13; x ^= x >> 7; x ^= x << 17;
		size_t L = 1 + (x >> 20) % ATOMIC_MAX;

		for (size_t j = 0; j < L; j++)
			rec[j] = (uint8_t)((w << 6) | j);
		for (;;) {
			ssize_t n;

			if (s->mode == 1) {
				struct pollfd pf = { fd, POLLOUT, 0 };

				poll(&pf, 1, 100);
			}
			n = write(fd, rec, L);
			if (n == (ssize_t)L)
				break;
			if (n < 0 && errno == EAGAIN && s->mode == 1) {
				if (now_s() >= s->t_end + 20)
					return NULL;
				continue;
			}
			s_err(s, NR + w, "writer %d: write(%zu) tra ve %zd errno=%d", w, L, n, errno);
			goto out;
		}
		for (size_t j = 0; j < L; j++)
			s->wh[w][rec[j]]++;
		s->wbytes[w] += L;
		s->wrec[w]++;
	}
out:
	close(fd);                         /* writer cuoi dong -> reader thay EOF */
	return NULL;
}

static void *s_reader(void *p)
{
	struct sarg *a = p;
	struct stress *s = a->s;
	int r = a->id, fd = s->fdr[r];
	uint8_t buf[256];
	uint64_t x = 0xD1B54A32D192ED03ULL * (r + 1);

	for (;;) {
		size_t len;
		ssize_t n;

		x ^= x << 13; x ^= x >> 7; x ^= x << 17;
		len = 1 + (x >> 20) % 200;
		if (s->mode == 1) {
			struct pollfd pf = { fd, POLLIN, 0 };

			poll(&pf, 1, 200);
		}
		n = read(fd, buf, len);
		if (n == 0)
			break;                 /* EOF: het writer, buffer rong */
		if (n < 0) {
			if (errno == EAGAIN && s->mode == 1)
				continue;
			s_err(s, r, "reader %d: read tra ve %zd errno=%d", r, n, errno);
			break;
		}
		for (ssize_t i = 0; i < n; i++) {
			uint8_t c = buf[i];

			if (i > 0 && (c & 63) != 0 && c != (uint8_t)(buf[i - 1] + 1)) {
				s_err(s, r, "reader %d: byte %#x sau %#x (xen ke/mat byte)", r, c, buf[i - 1]);
			}
			s->rh[r][c]++;
		}
		s->rbytes[r] += n;
	}
	return NULL;
}

static void stress_run(int mode, double secs)
{
	static struct stress s;            /* static: histogram lon */
	struct sarg wa[NW], ra[NR];
	double t0 = now_s();

	memset(&s, 0, sizeof(s));
	s.mode = mode;
	s.secs = secs;
	for (int i = 0; i < NW; i++)
		s.fdw[i] = open_dev(DEV0, O_WRONLY | (mode ? O_NONBLOCK : 0));
	for (int i = 0; i < NR; i++)
		s.fdr[i] = open_dev(DEV0, O_RDONLY | (mode ? O_NONBLOCK : 0));
	if (g_fail)
		return;
	s.t_end = t0 + secs;
	for (int i = 0; i < NR; i++) {
		ra[i].s = &s; ra[i].id = i;
		pthread_create(&ra[i].th, NULL, s_reader, &ra[i]);
	}
	for (int i = 0; i < NW; i++) {
		wa[i].s = &s; wa[i].id = i;
		pthread_create(&wa[i].th, NULL, s_writer, &wa[i]);
	}
	for (int i = 0; i < NW; i++)
		pthread_join(wa[i].th, NULL);
	/* writer da dong het: reader phai ket thuc trong 30 giay (EOF) */
	for (int i = 0; i < NR; i++) {
		struct timespec ts;

		clock_gettime(CLOCK_REALTIME, &ts);
		ts.tv_sec += 30;
		if (pthread_timedjoin_np(ra[i].th, NULL, &ts) != 0) {
			printf("  [FAIL] reader %d khong ket thuc sau khi het writer (treo/mat EOF)\n", i);
			g_fail++;
			note("TREO: reader %d khong thoat", i);
			printf("RESULT STRESS FAIL: %s\n", g_note);
			fflush(stdout);
			_exit(1);
		}
	}
	/* doi chieu */
	uint64_t wt = 0, rt = 0;
	uint64_t wsum[256] = { 0 }, rsum[256] = { 0 };

	for (int i = 0; i < NW; i++) {
		wt += s.wbytes[i];
		for (int c = 0; c < 256; c++)
			wsum[c] += s.wh[i][c];
	}
	for (int i = 0; i < NR; i++) {
		rt += s.rbytes[i];
		for (int c = 0; c < 256; c++)
			rsum[c] += s.rh[i][c];
	}
	for (int i = 0; i < NR + NW; i++)
		if (s.first_err[i][0])
			printf("  [FAIL] %s\n", s.first_err[i]);
	CHECK(atomic_load(&s.errors) == 0, "%d loi trong khi chay (xen ke / loi read-write)", atomic_load(&s.errors));
	CHECK(wt == rt, "tong byte ghi %llu != tong byte doc %llu (chenh %lld)",
	      (unsigned long long)wt, (unsigned long long)rt, (long long)rt - (long long)wt);
	int bad = 0;

	for (int c = 0; c < 256; c++) {
		if (wsum[c] != rsum[c]) {
			if (bad++ < 5)
				printf("  [FAIL] gia tri byte %#04x: ghi %llu lan, doc %llu lan\n", c,
				       (unsigned long long)wsum[c], (unsigned long long)rsum[c]);
			g_fail++;
		}
	}
	double dt = now_s() - t0;

	printf("  ghi %llu byte (%llu record), doc %llu byte, %.1f s, %.1f MB/s\n",
	       (unsigned long long)wt,
	       (unsigned long long)(s.wrec[0] + s.wrec[1] + s.wrec[2] + s.wrec[3]),
	       (unsigned long long)rt, dt, rt / 1e6 / dt);
	note("%d writer + %d reader, %.0f s, %llu byte, %s", NW, NR, dt, (unsigned long long)rt,
	     g_fail ? "CO LOI" : "khong mat/trung/xen ke");
}

static void t14(void)
{
	const char *e = getenv("SB_STRESS_SECS");

	stress_run(0, e ? atof(e) : 60.0);
}

static void t15(void)
{
	const char *e = getenv("SB_STRESS2_SECS");

	stress_run(1, e ? atof(e) : 20.0);
}

/* ======================================================================= */
struct tcase { const char *id; const char *name; void (*fn)(void); int stress; };

static const struct tcase tests[] = {
	{ "T01", "thiet bi + lseek ESPIPE", t01, 0 },
	{ "T02", "hai thiet bi doc lap", t02, 0 },
	{ "T03", "read dung thu tu va xoa byte", t03, 0 },
	{ "T04", "read ngu khi rong", t04, 0 },
	{ "T05", "EOF khi khong con writer", t05, 0 },
	{ "T06", "write >64 luu nhieu nhat co the", t06, 0 },
	{ "T07", "write ngu khi day", t07, 0 },
	{ "T08", "write <=64 toan ven", t08, 0 },
	{ "T09", "O_NONBLOCK -> EAGAIN", t09, 0 },
	{ "T10", "tin hieu -> ERESTARTSYS", t10, 0 },
	{ "T11", "EFAULT", t11, 0 },
	{ "T12", "poll", t12, 0 },
	{ "T14", "stress 4W+4R chan (>=60 s)", t14, 1 },
	{ "T15", "stress 4W+4R nonblock+poll", t15, 1 },
};

static void read_capacity(void)
{
	FILE *f = fopen("/sys/module/sbpipe/parameters/capacity", "r");
	unsigned long c = 0;

	if (!f || fscanf(f, "%lu", &c) != 1 || c == 0) {
		fprintf(stderr, "Khong doc duoc capacity (module sbpipe chua nap?)\n");
		exit(2);
	}
	fclose(f);
	CAP = c;
}

static int run_one(const struct tcase *t)
{
	g_fail = 0;
	g_note[0] = 0;
	printf("== %s: %s (capacity=%zu)\n", t->id, t->name, CAP);
	fflush(stdout);
	t->fn();
	printf("RESULT %s %s: %s\n", t->id, g_fail ? "FAIL" : "PASS", g_note);
	fflush(stdout);
	return g_fail ? 1 : 0;
}

int main(int argc, char **argv)
{
	int rc = 0;

	setvbuf(stdout, NULL, _IOLBF, 0);
	if (argc < 2) {
		fprintf(stderr, "dung: %s list | all | T01..T12 | T14 | T15\n", argv[0]);
		return 2;
	}
	if (!strcmp(argv[1], "list")) {
		for (size_t i = 0; i < sizeof(tests) / sizeof(tests[0]); i++)
			printf("%s  %s\n", tests[i].id, tests[i].name);
		return 0;
	}
	read_capacity();
	alarm(getenv("SB_STRESS_SECS") ? (unsigned)atoi(getenv("SB_STRESS_SECS")) + 150 : 240);
	for (size_t i = 0; i < sizeof(tests) / sizeof(tests[0]); i++) {
		if (!strcmp(argv[1], "all") ? tests[i].stress : strcmp(argv[1], tests[i].id))
			continue;
		rc |= run_one(&tests[i]);
		if (strcmp(argv[1], "all"))
			return rc;
	}
	if (strcmp(argv[1], "all")) {
		fprintf(stderr, "khong co test %s\n", argv[1]);
		return 2;
	}
	return rc;
}
