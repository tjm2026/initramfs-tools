/* copy_file: Copy one file to the initramfs preparation directory */

#define _GNU_SOURCE

#include <assert.h>
#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <err.h>
#include <sys/fcntl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

/* Path buffer structure */
struct path_buf {
	char *str;	/* string buffer */
	size_t len;	/* current length */
	size_t cap;	/* capacity of buffer, not including null terminator */
};

static void path_grow(struct path_buf *buf, size_t min_cap)
{
	if (buf->cap >= min_cap)
		return;

	/* Grow by at least a factor of 2 */
	if (min_cap < buf->cap * 2)
		min_cap = buf->cap * 2;

	buf->str = realloc(buf->str, min_cap + 1);
	if (!buf->str)
		err(2, "realloc");
	buf->cap = min_cap;
}

static void path_set(struct path_buf *dest, const char *str)
{
	size_t len = strlen(str);

	path_grow(dest, len);
	memcpy(dest->str, str, len + 1);
	dest->len = len;
}

static void path_init_str(struct path_buf *buf, const char *str)
{
	buf->str = NULL;
	buf->cap = 0;
	path_set(buf, str);
}

static void path_init_cap(struct path_buf *buf, size_t min_cap)
{
	buf->str = NULL;
	buf->cap = 0;
	path_grow(buf, min_cap);
}

static void path_free(struct path_buf *buf)
{
	free(buf->str);
	buf->str = NULL;
	buf->len = 0;
	buf->cap = 0;
}

static void path_copy(struct path_buf *dest, const struct path_buf *src)
{
	path_grow(dest, src->len);
	memcpy(dest->str, src->str, src->len + 1);
	dest->len = src->len;
}

static void path_move(struct path_buf *dest, struct path_buf *src)
{
	path_free(dest);

	*dest = *src;
}

static bool path_ends_with_slash(const struct path_buf *path)
{
	return path->len > 0 && path->str[path->len - 1] == '/';
}

/*
 * Join 2 path parts.  We treat right as relative even if it starts
 * with a '/'.
 */
static void path_join(struct path_buf *result,
		      const struct path_buf *left,
		      const struct path_buf *right)
{
	struct path_buf new_path;
	size_t len;

	/* Maximum length is sum of input lengths + 1 for extra '/' */
	path_init_cap(&new_path, left->len + 1 + right->len);

	memcpy(new_path.str, left->str, left->len);
	len = left->len;

	/*
	 * Insert '/' if left doesn't end with one and right doesn't
	 * start with one
	 */
	if (!path_ends_with_slash(left) && right->str[0] != '/')
		new_path.str[len++] = '/';

	memcpy(new_path.str + len, right->str, right->len);
	len += right->len;

	new_path.str[len] = 0;
	new_path.len = len;
	path_move(result, &new_path);
}

static void path_basename(struct path_buf *result,
			  const struct path_buf *path)
{
	struct path_buf new_path;
	size_t off;

	/* Find offset of basename */
	off = path->len;
	while (off && path->str[off - 1] != '/')
		--off;

	path_init_str(&new_path, path->str + off);
	path_move(result, &new_path);
}

/* Canoicalise path, looking at the filesystem and resolving symlinks */
static void path_canon_fs(struct path_buf *result,
			  const struct path_buf *path)
{
	char canon_path_buf[PATH_MAX];

	if (!realpath(path->str, canon_path_buf))
		err(2, "realpath");

	path_set(result, canon_path_buf);
}

/*
 * Canonicalise path without looking at the filesystem, like "realpath
 * -ms".  Also treat the path as absolute even if it doesn't start
 * with a '/'.
 */
static void path_canon_no_fs(struct path_buf *result,
			     const struct path_buf *path)
{
	struct path_buf new_path;
	const char *in;
	char *out;
	size_t comp_len;

	/* Maximum length is original + 1 (adding '/' at front) */
	path_init_cap(&new_path, 1 + path->len);

	/* Iterate over input path components */
	in = path->str;
	out = new_path.str;
	for (;;) {
		in += strspn(in, "/");
		comp_len = strcspn(in, "/");
		if (comp_len == 0) {
			break;
		} else if (comp_len == 1 && *in == '.') {
			/* '.' -> ignore */
		} else if (comp_len == 2 && in[0] == '.' && in[1] == '.') {
			/* '..' -> remove last component */
			while (out != new_path.str && *--out != '/')
				;
		} else {
			/* append */
			*out++ = '/';
			memcpy(out, in, comp_len);
			out += comp_len;
		}
		in += comp_len;
	}

	/* Change empty path to '/' */
	if (out == new_path.str)
		*out++ = '/';

	*out = 0;
	new_path.len = out - new_path.str;
	path_move(result, &new_path);
}

static bool path_equal(const struct path_buf *left,
		       const struct path_buf *right)
{
	return left->len == right->len &&
		memcmp(left->str, right->str, left->len) == 0;
}

/* Detect whether a canonicalised absolute path would be usr-merged */
static bool path_gets_usr_merged(const struct path_buf *path)
{
	return strncmp(path->str, "/bin/", 5) == 0 ||
		strncmp(path->str, "/lib", 4) == 0 ||
		strncmp(path->str, "/sbin/", 6) == 0;
}

/*
 * Return path string, skipping any initial slashes to ensure it's
 * treated as relative
 */
static const char *path_str_rel(const struct path_buf *path)
{
	return path->str + strspn(path->str, "/");
}

static void path_make_rel(struct path_buf *result,
			  const struct path_buf *base,
			  const struct path_buf *path)
{
	const char *base_p = base->str, *path_p = path->str;
	size_t base_comp_len, path_comp_len, path_rest_len;
	struct path_buf new_path;
	char *new_path_p;

	assert(base->str[0] == '/');
	assert(path->str[0] == '/');

	/*
	 * Maximum length: base and path can have different
	 * top-level directories and base can have 1 component per 2
	 * bytes that turns into "../" in the relative path
	 */
	path_init_cap(&new_path, base->len + 1 / 2 * 3 + path->len);
	new_path_p = new_path.str;

	/* Skip over matching initial components */
	for (;;) {
		bool comps_match;

		base_p += strspn(base_p, "/");
		base_comp_len = strcspn(base_p, "/");
		path_p += strspn(path_p, "/");
		path_comp_len = strcspn(path_p, "/");
		comps_match = base_comp_len == path_comp_len &&
			memcmp(base_p, path_p, base_comp_len) == 0 &&
			base_p[base_comp_len];
		base_p += base_comp_len;
		if (!comps_match)
			break;
		path_p += path_comp_len;
	}

	/* Append "../" components for rest of base */
	while (*base_p) {
		memcpy(new_path_p, "../", 3);
		new_path_p += 3;
		base_p += strspn(base_p, "/");
		base_p += strcspn(base_p, "/");
	}

	/* Append rest of path path */
	path_rest_len = path->str + path->len - path_p;
	memcpy(new_path_p, path_p, path_rest_len + 1);
	new_path.len = new_path_p - new_path.str + path_rest_len;

	path_move(result, &new_path);
}

static bool path_ensure_ancestors(int root_dir_fd, const struct path_buf *path)
{
	char *p = path->str;

	for (;;) {
		p += strspn(p, "/");
		p += strcspn(p, "/");

		/* Stop if this is the last component */
		if (*p == 0)
			return true;

		/* Try to create directory; it's fine if it already exists */
		*p = 0;
		if (mkdirat(root_dir_fd, path_str_rel(path), 0777) < 0 &&
		    errno != EEXIST) {
			*p = '/';
			return false;
		}
		*p = '/';
	}
}

static bool path_copy_file(int destdir_fd, const struct path_buf *src,
			   const struct path_buf *target)
{
	const char *argv[5];
	int pid, wstatus;

	argv[0] = "cp";
	argv[1] = "-pP";
	argv[2] = src->str;
	argv[3] = path_str_rel(target);
	argv[4] = NULL;

	fflush(NULL);

	pid = fork();
	if (pid < 0)
		errx(2, "fork");

	/* Child */
	if (pid == 0) {
		if (fchdir(destdir_fd) < 0)
			err(2, "chdir");
		execvp("cp", (char **)argv);
		_exit(127);
	}

	/* Parent */
	return waitpid(pid, &wstatus, 0) == pid &&
		WIFEXITED(wstatus) &&
		WEXITSTATUS(wstatus) == 0;
}

/*
 * Detect whether host is usr-merged.  We assume that /bin, /lib*, and
 * /sbin are either all real directories or all symlinks into /usr,
 * and only check /bin.
 */
static bool host_is_usr_merged(void)
{
	char target_buf[PATH_MAX];
	ssize_t target_len;
	struct path_buf target;

	target_len = readlink("/bin", target_buf, sizeof(target_buf) - 1);
	if (target_len < 0)
		return false;
	target_buf[target_len] = 0;

	path_init_str(&target, target_buf);
	path_canon_no_fs(&target, &target);
	return strcmp(target.str, "/usr/bin") == 0;
}

int main(int argc, char **argv)
{
	struct path_buf usr_prefix, src, target, link_target;
	struct stat src_stat, target_stat;
	const char *env_str, *type;
	int destdir_fd;
	bool verbose;

	/* Process environment variables */
	env_str = getenv("DESTDIR");
	if (!env_str)
		errx(2, "DESTDIR is not set");
	destdir_fd = open(env_str, O_PATH | O_DIRECTORY);
	if (destdir_fd < 0)
		err(2, "%s", env_str);
	env_str = getenv("verbose");
	verbose = env_str && strcmp(env_str, "y") == 0;

	path_init_str(&usr_prefix, "/usr");

	/* Check arguments */
	if (argc != 3 && argc != 4)
		errx(2, "wrong number of arguments");
	type = argv[1];
	path_init_str(&src, argv[2]);
	path_init_str(&target, argc >= 4 ? argv[3] : argv[2]);
	if (stat(src.str, &src_stat) < 0)
		err(2, "%s '%s'", type, src.str);
	if (!S_ISREG(src_stat.st_mode))
		errx(2, "%s '%s' is not a file", type, src.str);

	/* Handle target being a directory */
	if (path_ends_with_slash(&target) ||
	    (fstatat(destdir_fd, path_str_rel(&target), &target_stat, 0) == 0 &&
	     S_ISDIR(target_stat.st_mode))) {
		struct path_buf src_base;

		path_init_cap(&src_base, 0);
		path_basename(&src_base, &src);
		path_join(&target, &target, &src_base);
	}

	/* Canonicalise src and target for path_gets_usr_merged() */
	path_canon_no_fs(&src, &src);
	path_canon_no_fs(&target, &target);

	/* Canonicalise source and target for usr-merge */
	if (path_gets_usr_merged(&src) && host_is_usr_merged())
		path_join(&src, &usr_prefix, &src);
	if (path_gets_usr_merged(&target))
		path_join(&target, &usr_prefix, &target);

	/* Check if already copied */
	if (fstatat(destdir_fd, path_str_rel(&target), &target_stat, 0) == 0)
		return 1;

	if (!path_ensure_ancestors(destdir_fd, &target))
		err(2, "mkdir");

	/*
	 * Check whether source or one of its ancestors is a symlink.
	 * If so, copy the symlink target and make the target a symlink
	 * too.  We don't need to replicate a chain of links completely;
	 * just link directly to the ultimate target.
	 */
	path_init_cap(&link_target, src.len);
	path_canon_fs(&link_target, &src);
	if (!path_equal(&link_target, &src)) {
		/* Update source for the copy */
		path_copy(&src, &link_target);

		/* Canonicalise usr-merged target directories */
		if (path_gets_usr_merged(&link_target))
			path_join(&link_target, &usr_prefix, &link_target);

		if (!path_equal(&link_target, &target)) {
			struct path_buf link_target_rel;

			path_init_cap(&link_target_rel, 0);

			if (verbose)
				printf("Adding %s-link %s\n", type, target.str);

			/*
			 * Create a relative link so it always points
			 * to the right place
			 */
			path_make_rel(&link_target_rel, &target, &link_target);
			if (symlinkat(link_target_rel.str, destdir_fd,
				      path_str_rel(&target)) < 0)
				err(2, "%s", target.str);
		}

		/* Copy the link target if it doesn't already exist */
		path_copy(&target, &link_target);
		if (fstatat(destdir_fd, path_str_rel(&target), &target_stat, 0)
		    == 0)
			return 0;
		if (!path_ensure_ancestors(destdir_fd, &target))
			err(2, "mkdir");
	}

	if (verbose)
		printf("Adding %s %s\n", type, src.str);

	if (!path_copy_file(destdir_fd, &src, &target))
		errx(2, "cp failed");
	return 0;
}
