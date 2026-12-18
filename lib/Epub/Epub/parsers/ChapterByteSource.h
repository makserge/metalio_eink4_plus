#pragma once

#include <cstddef>

// In-memory input for ChapterHtmlSlimParser that replaces its HTML file while
// the chapter is still being inflated on another task (see
// Epub/HtmlInflateStream.h). Kept free of FreeRTOS so the parser stays
// host-testable. All calls come from the parsing task only.
class ChapterByteSource {
 public:
  virtual ~ChapterByteSource() = default;

  // Sequential read. Copies up to maxBytes, waiting while the producer has
  // nothing new yet. Returns 0 only once the producer has ended (success or
  // failure) and every produced byte was read.
  virtual size_t read(void* dst, size_t maxBytes) = 0;
  // Look-ahead read at an absolute offset (table column planning). Waits until
  // the offset is produced or the producer ends; 0 past the end / on failure.
  // Does not move the sequential cursor.
  virtual size_t readAt(size_t offset, void* dst, size_t maxBytes) = 0;
  // Final size of the input (known up front).
  virtual size_t totalBytes() const = 0;
  // Bytes handed out by read() so far.
  virtual size_t bytesRead() const = 0;
  // The producer failed; the input is incomplete.
  virtual bool failed() const = 0;
  // The producer succeeded and read() has returned every byte.
  virtual bool drained() const = 0;
};
