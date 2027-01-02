/*
 * Hontoh RTOS player glue - streaming FT_New_Face() for FreeType.
 *
 * The prebuilt libfreetype.a uses the generic POSIX ftsystem.o: its
 * FT_Stream_Open() opens the font, tries mmap(), and when mmap() fails it
 * mallocs the *entire* font file and reads it into RAM.  That is fatal on
 * the V1: the UI font chain opens japanese.otf (4.8 MB), japanese-bold.otf
 * (4.8 MB), korean.otf (1.9 MB) and the Latin/script faces (~12.4 MB in
 * total) while the player's heap is only ~16 MB.  There is no MMU, so a
 * file-backed mmap cannot succeed either.
 *
 * Instead, wrap FreeType's FT_New_Face() at the linker level and open the
 * face through FT_Open_Face() with a custom FT_Stream whose read callback
 * reads only the requested bytes through the VFS (assetfs or FatFs).  Font
 * files are then streamed on demand - nothing but FreeType's face tables
 * and glyph cache stay in RAM - and the compressed assetfs entries are
 * still decompressed once into their fd buffer by the normal open path.
 *
 * FT_OPEN_STREAM makes FreeType call stream->close on both errors and
 * FT_Done_Face(); that callback releases the fd and the stream object.
 */
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>

#include <ft2build.h>
#include FT_FREETYPE_H
#include FT_SYSTEM_H
#include FT_ERRORS_H

struct rtos_ft_stream {
	FT_StreamRec rec;	/* must be the first member: callbacks get &rec */
	int fd;
};

static unsigned long rtos_ft_stream_read(FT_Stream stream,
					 unsigned long offset,
					 unsigned char *buffer,
					 unsigned long count)
{
	struct rtos_ft_stream *s = (struct rtos_ft_stream *)stream;
	unsigned long done = 0;

	if (!s || s->fd < 0 || !buffer || count == 0u)
		return 0u;
	if (offset >= stream->size)
		return 0u;
	if (count > stream->size - offset)
		count = stream->size - offset;
	if (lseek(s->fd, (off_t)offset, SEEK_SET) < 0)
		return 0u;
	while (done < count) {
		ssize_t r = read(s->fd, buffer + done, (size_t)(count - done));

		if (r <= 0)
			break;
		done += (unsigned long)r;
	}
	return done;
}

static void rtos_ft_stream_close(FT_Stream stream)
{
	struct rtos_ft_stream *s = (struct rtos_ft_stream *)stream;

	if (!s)
		return;
	if (s->fd >= 0)
		close(s->fd);
	free(s);
}

FT_Error __wrap_FT_New_Face(FT_Library library, const char *pathname,
			    FT_Long face_index, FT_Face *aface)
{
	struct rtos_ft_stream *s;
	struct stat st;
	FT_Open_Args args;
	FT_Error err;
	int fd;

	if (!library || !pathname || !aface)
		return FT_Err_Invalid_Argument;

	fd = open(pathname, O_RDONLY);
	if (fd < 0)
		return FT_Err_Cannot_Open_Resource;
	if (fstat(fd, &st) != 0 || st.st_size <= 0) {
		close(fd);
		return FT_Err_Cannot_Open_Stream;
	}

	s = (struct rtos_ft_stream *)calloc(1, sizeof(*s));
	if (!s) {
		close(fd);
		return FT_Err_Out_Of_Memory;
	}
	s->fd = fd;
	s->rec.size = (unsigned long)st.st_size;
	s->rec.pos = 0;
	s->rec.read = rtos_ft_stream_read;
	s->rec.close = rtos_ft_stream_close;
	s->rec.memory = NULL;

	memset(&args, 0, sizeof(args));
	args.flags = FT_OPEN_STREAM;
	args.stream = &s->rec;

	/* On any error (and on FT_Done_Face for success) FreeType invokes
	 * stream->close, which releases s and its fd. */
	err = FT_Open_Face(library, &args, face_index, aface);
	return err;
}
