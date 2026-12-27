#include <kernel/tty/tty.hpp>
#include <kernel/scheduler.hpp>
#include <kernel/hal_interface.hpp>

namespace kernel::tty {

KVtty::KVtty() = default;

kstd::expected<size_t, kstd::error_code> KVtty::source_write(const uint8_t *src, size_t count) {
  kstd::unique_lock lock(m_lock);
  if (m_sourceClosed || m_sinkClosed) {
    return kstd::unexpected(kernel::KernelError::InvalidState);
  }

  size_t processed = 0;
  for (size_t i = 0; i < count; ++i) {
    uint8_t ch = src[i];

    if (m_config.inputFlags & TTY_ISTRIP) ch &= 0x7f;
    if (ch == '\r' && (m_config.inputFlags & TTY_IGNCR)) {
      continue;
    }
    if ((m_config.inputFlags & TTY_INLCR) && ch == '\n') {
      ch = '\r';
    } else if ((m_config.inputFlags & TTY_ICRNL) && ch == '\r') {
      ch = '\n';
    }

    if (!(m_config.localFlags & TTY_ICANON)) {
      // Raw mode: pass byte directly to sink in ring
      if (!m_sinkInRing.full()) {
        m_sinkInRing.push(ch);
        if (m_config.localFlags & TTY_TERM_ECHO) {
          if ((m_config.outputFlags & (TTY_OPOST | TTY_ONLCR)) ==
                  (TTY_OPOST | TTY_ONLCR) && ch == '\n') {
            const uint8_t crnl[2] = {'\r', '\n'};
            m_sourceOutRing.write(crnl, 2);
          } else {
            m_sourceOutRing.push(ch);
          }
        }
        processed++;
      } else {
        break;
      }
      continue;
    }

    // Canonical (cooked) mode
    processed++;
    if (ch == m_config.eraseChar || ch == '\b') {
      if (m_editLen > 0) {
        m_editLen--;
        if ((m_config.localFlags & (TTY_TERM_ECHO | TTY_ECHOE)) ==
            (TTY_TERM_ECHO | TTY_ECHOE)) {
          const uint8_t eraseSeq[3] = {'\b', ' ', '\b'};
          m_sourceOutRing.write(eraseSeq, 3);
        }
      }
    } else if (ch == m_config.killChar) {
      if ((m_config.localFlags & (TTY_TERM_ECHO | TTY_ECHOK)) ==
          (TTY_TERM_ECHO | TTY_ECHOK)) {
        const uint8_t eraseSeq[3] = {'\b', ' ', '\b'};
        for (size_t k = 0; k < m_editLen; ++k) {
          m_sourceOutRing.write(eraseSeq, 3);
        }
      }
      m_editLen = 0;
    } else if (ch == m_config.eofChar) {
      if (m_editLen > 0) {
        m_sinkInRing.write(m_editBuffer, m_editLen);
        m_editLen = 0;
      } else {
        m_eofSignaled = true;
      }
    } else if (ch == '\n' || (m_config.eolChar && ch == m_config.eolChar)) {
      if (m_editLen < kMaxEditBufferSize) {
        m_editBuffer[m_editLen++] = '\n';
      } else {
        m_editBuffer[kMaxEditBufferSize - 1] = '\n';
      }
      if ((m_config.localFlags & TTY_TERM_ECHO) ||
          (m_config.localFlags & TTY_ECHONL)) {
        if ((m_config.outputFlags & (TTY_OPOST | TTY_ONLCR)) ==
            (TTY_OPOST | TTY_ONLCR)) {
          const uint8_t crnl[2] = {'\r', '\n'};
          m_sourceOutRing.write(crnl, 2);
        } else {
          m_sourceOutRing.push('\n');
        }
      }
      m_sinkInRing.write(m_editBuffer, m_editLen);
      m_editLen = 0;
    } else {
      if (m_editLen < kMaxEditBufferSize) {
        m_editBuffer[m_editLen++] = ch;
        if (m_config.localFlags & TTY_TERM_ECHO) {
          m_sourceOutRing.push(ch);
        }
      }
    }
  }

  if (!m_sinkInRing.empty() || m_eofSignaled) KE_EVENT_Signal(m_inputReady, true);
  return processed;
}

size_t KVtty::source_read(uint8_t *dst, size_t count) {
  kstd::unique_lock lock(m_lock);
  if (count == 0) return 0;
  return m_sourceOutRing.read(dst, count);
}

bool KVtty::source_has_data() const {
  kstd::unique_lock lock(m_lock);
  return !m_sourceOutRing.empty();
}

void KVtty::close_source() {
  kstd::unique_lock lock(m_lock);
  m_sourceClosed = true;
  KE_EVENT_Signal(m_inputReady, true);
}

bool KVtty::is_source_closed() const {
  kstd::unique_lock lock(m_lock);
  return m_sourceClosed;
}

kstd::expected<size_t, kstd::error_code> KVtty::sink_write(const uint8_t *src, size_t count) {
  kstd::unique_lock lock(m_lock);
  if (m_sinkClosed || m_sourceClosed) {
    return kstd::unexpected(kernel::KernelError::InvalidState);
  }

  size_t written = 0;
  for (size_t i = 0; i < count; ++i) {
    uint8_t ch = src[i];
    if ((m_config.outputFlags & (TTY_OPOST | TTY_ONLCR)) ==
            (TTY_OPOST | TTY_ONLCR) && ch == '\n') {
      if (m_sourceOutRing.available() < 2) {
        break;
      }
      m_sourceOutRing.push('\r');
      m_sourceOutRing.push('\n');
      written++;
    } else {
      if (!m_sourceOutRing.push(ch)) {
        break;
      }
      written++;
    }
  }
  return written;
}

size_t KVtty::sink_read(uint8_t *dst, size_t count) {
  kstd::unique_lock lock(m_lock);
  if (count == 0) return 0;

  if (m_sinkInRing.empty()) {
    if (m_eofSignaled) {
      m_eofSignaled = false;
      return 0;
    }
    if (m_sourceClosed) {
      return 0;
    }
    return 0;
  }

  return m_sinkInRing.read(dst, count);
}

bool KVtty::sink_has_data() const {
  kstd::unique_lock lock(m_lock);
  return !m_sinkInRing.empty();
}

kstd::error_code KVtty::sink_read_wait(uint8_t *dst, size_t count, size_t &transferred) {
  transferred = 0;
  if (!count) return {};
  for (;;) {
    auto timeout = kernel::WAIT_INFINITE;
    {
      kstd::unique_lock lock(m_lock);
      if (m_deviceRundown) return kernel::KernelError::InvalidState;
      const bool canonical = (m_config.localFlags & TTY_ICANON) != 0;
      const size_t minimum =
          canonical ? 1 : static_cast<size_t>(m_config.minBytes);
      if ((!m_sinkInRing.empty() &&
           (minimum == 0 || m_config.readTimeout || m_sinkInRing.size() >= minimum))) {
        transferred = m_sinkInRing.read(dst, count);
        return {};
      }
      // EOF: success with zero bytes transferred
      if (m_eofSignaled || m_sourceClosed || m_sinkClosed) {
        m_eofSignaled = false;
        return {};
      }
      if (!canonical && minimum == 0 && m_config.readTimeout == 0) return {};
      if (!canonical && m_config.readTimeout)
        timeout = kstd::chrono::milliseconds(
            static_cast<uint32_t>(m_config.readTimeout) * 100);
      // Reset under the TTY lock; a writer after unlock leaves a sticky signal.
      const uintptr_t state = HAL_CPU_SaveAndDisableInterrupts();
      m_inputReady.Reset();
      HAL_CPU_RestoreInterrupts(state);
    }
    const auto status = KE_SCHED_WaitForHeader(m_inputReady, timeout);
    if (status && status != kernel::KernelError::Timeout)
      return status;
    if (status == kernel::KernelError::Timeout) {
      kstd::unique_lock lock(m_lock);
      transferred = m_sinkInRing.read(dst, count);
      if (timeout == kernel::WAIT_INFINITE && transferred == 0)
        return status;
      return {};
    }
  }
}

void KVtty::close_sink() {
  kstd::unique_lock lock(m_lock);
  m_sinkClosed = true;
  KE_EVENT_Signal(m_inputReady, true);
}

bool KVtty::is_sink_closed() const {
  kstd::unique_lock lock(m_lock);
  return m_sinkClosed;
}

void KVtty::mark_device_attached() {
  kstd::unique_lock lock(m_lock);
  m_deviceDetached = false;
  m_deviceRundown = false;
}

void KVtty::mark_device_rundown() {
  kstd::unique_lock lock(m_lock);
  m_deviceRundown = true;
  KE_EVENT_Signal(m_inputReady, true);
}

void KVtty::mark_device_detached() {
  kstd::unique_lock lock(m_lock);
  m_deviceDetached = true;
}

bool KVtty::is_device_detached() const {
  kstd::unique_lock lock(m_lock);
  return m_deviceDetached;
}

TtyConfig KVtty::get_config() const {
  kstd::unique_lock lock(m_lock);
  return m_config;
}

void KVtty::set_config(const TtyConfig &config) {
  kstd::unique_lock lock(m_lock);
  m_config = config;
}

uint32_t KVtty::get_flags() const {
  kstd::unique_lock lock(m_lock);
  uint32_t flags = 0;
  if (m_config.localFlags & TTY_TERM_ECHO) flags |= TTY_ECHO;
  if (m_config.localFlags & TTY_ICANON) flags |= TTY_CANONICAL;
  if (m_config.inputFlags & TTY_ICRNL) flags |= TTY_CR_TO_NL;
  if ((m_config.outputFlags & (TTY_OPOST | TTY_ONLCR)) ==
      (TTY_OPOST | TTY_ONLCR)) {
    flags |= TTY_NL_TO_CRNL;
  }
  return flags;
}

void KVtty::set_flags(uint32_t flags) {
  kstd::unique_lock lock(m_lock);
  m_config.inputFlags =
      (m_config.inputFlags & ~TTY_ICRNL) |
      ((flags & TTY_CR_TO_NL) ? TTY_ICRNL : 0);
  m_config.outputFlags =
      (m_config.outputFlags & ~(TTY_OPOST | TTY_ONLCR)) |
      ((flags & TTY_NL_TO_CRNL) ? (TTY_OPOST | TTY_ONLCR) : 0);
  m_config.localFlags =
      (m_config.localFlags & ~(TTY_TERM_ECHO | TTY_ICANON)) |
      ((flags & TTY_ECHO) ? TTY_TERM_ECHO : 0) |
      ((flags & TTY_CANONICAL) ? TTY_ICANON : 0);
}

WinSize KVtty::get_winsize() const {
  kstd::unique_lock lock(m_lock);
  return m_config.size;
}

void KVtty::set_winsize(const WinSize &ws) {
  kstd::unique_lock lock(m_lock);
  m_config.size = ws;
}

void KVtty::flush() {
  kstd::unique_lock lock(m_lock);
  m_sinkInRing.clear();
  m_sourceOutRing.clear();
  m_editLen = 0;
  m_eofSignaled = false;
}

}// namespace kernel::tty
