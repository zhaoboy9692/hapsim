package manager

import (
	"bytes"
	"encoding/binary"
	"errors"
	"fmt"
	"image"
	"image/png"
	"os"
	"sync/atomic"
	"syscall"
	"unsafe"
)

// Shared memory framebuffer formats supported by Go control plane & `hapsim serve`:
//
//  1. HFB1 (v1/v2 linear mirror):
//     [0..4]   magic "HFB1"
//     [4..8]   version (uint32 = 1)
//     [8..12]  width (uint32)
//     [12..16] height (uint32)
//     [16..20] stride (uint32, bytes per row, BGRA8888)
//     [20..24] reserved
//     [24..32] seq (uint64)
//     [32..]   BGRA8888 pixel data (height * stride bytes)
//
//  2. HSHM (v2 lock-free triple-buffered ring, 100% binary-compatible with
//     `rust/crates/hapsim-shm` ShmHeader & `native/bridge/hapsim_shm.h` HapsimShmHeader):
//     [0..4]   magic         = 0x4D485348 ("HSHM")
//     [4..8]   version       = 1
//     [8..12]  header_bytes  = 64
//     [12..16] slot_count    = 3
//     [16..20] slot_capacity (bytes per slot, aligned 16K)
//     [20..24] pixel_format  (1 = BGRA8888, 2 = RGBA8888)
//     [24..28] width         (atomic uint32)
//     [28..32] height        (atomic uint32)
//     [32..36] stride        (atomic uint32)
//     [36..40] active_slot   (atomic uint32)
//     [40..48] seq           (atomic uint64)
//     [48..56] timestamp_ns  (atomic uint64)
//     [56..60] writer_pid    (atomic uint32)
//     [60..64] flags         (atomic uint32: bit0=WRITER_ALIVE, bit1=SKIP_JPEG)
//     [64..]   slot_count * slot_capacity contiguous pixel slots

const (
	HFB1HeaderSize = 32
	HSHMHeaderSize = 64
	PixelFmtBGRA   = 1
	PixelFmtRGBA   = 2
	FlagWriterLive = 1 << 0
	FlagSkipJPEG   = 1 << 1
)

var (
	MagicHFB1 = []byte("HFB1")
	MagicHSHM = []byte("HSHM")
)

// FrameSnapshot is a consistent snapshot of the latest shared-memory frame.
type FrameSnapshot struct {
	Magic       string
	Width       int
	Height      int
	Stride      int
	Format      uint32
	Seq         uint64
	TimestampNs uint64
	WriterPID   uint32
	Flags       uint32
	Pixels      []byte
}

// ShmReader maps a HFB1 or HSHM shared-memory file read-only via mmap for <1ms frame reads.
type ShmReader struct {
	path string
	file *os.File
	data []byte
}

// OpenShmReader maps an existing shared framebuffer file.
func OpenShmReader(path string) (*ShmReader, error) {
	f, err := os.Open(path)
	if err != nil {
		return nil, err
	}
	st, err := f.Stat()
	if err != nil {
		_ = f.Close()
		return nil, err
	}
	if st.Size() < HFB1HeaderSize {
		_ = f.Close()
		return nil, fmt.Errorf("shm file too small (%d B)", st.Size())
	}
	mapped, err := syscall.Mmap(int(f.Fd()), 0, int(st.Size()), syscall.PROT_READ, syscall.MAP_SHARED)
	if err != nil {
		_ = f.Close()
		return nil, err
	}
	return &ShmReader{path: path, file: f, data: mapped}, nil
}

// Close unmaps and closes the shared-memory file.
func (r *ShmReader) Close() error {
	if r == nil {
		return nil
	}
	var err error
	if r.data != nil {
		err = syscall.Munmap(r.data)
		r.data = nil
	}
	if r.file != nil {
		if cerr := r.file.Close(); err == nil {
			err = cerr
		}
		r.file = nil
	}
	return err
}

// ReadLatest atomically reads the newest complete frame into a fresh byte slice.
func (r *ShmReader) ReadLatest() (*FrameSnapshot, error) {
	if r == nil || len(r.data) < HFB1HeaderSize {
		return nil, errors.New("shm reader not mapped")
	}
	if bytes.Equal(r.data[:4], MagicHSHM) {
		return r.readHSHM()
	}
	if bytes.Equal(r.data[:4], MagicHFB1) {
		return r.readHFB1()
	}
	return nil, fmt.Errorf("unknown shm magic: %q", r.data[:4])
}

func (r *ShmReader) readHFB1() (*FrameSnapshot, error) {
	seq1 := atomic.LoadUint64((*uint64)(unsafe.Pointer(&r.data[24])))
	w := int(binary.LittleEndian.Uint32(r.data[8:12]))
	h := int(binary.LittleEndian.Uint32(r.data[12:16]))
	stride := int(binary.LittleEndian.Uint32(r.data[16:20]))
	if w <= 0 || h <= 0 || stride < w*4 {
		return nil, fmt.Errorf("invalid HFB1 geometry %dx%d stride=%d", w, h, stride)
	}
	need := HFB1HeaderSize + h*stride
	if need > len(r.data) {
		return nil, fmt.Errorf("HFB1 truncated: need %d have %d", need, len(r.data))
	}
	pix := make([]byte, h*stride)
	copy(pix, r.data[HFB1HeaderSize:need])
	seq2 := atomic.LoadUint64((*uint64)(unsafe.Pointer(&r.data[24])))
	return &FrameSnapshot{
		Magic:  "HFB1",
		Width:  w,
		Height: h,
		Stride: stride,
		Format: PixelFmtBGRA,
		Seq:    max(seq1, seq2),
		Pixels: pix,
	}, nil
}

func (r *ShmReader) readHSHM() (*FrameSnapshot, error) {
	if len(r.data) < HSHMHeaderSize {
		return nil, errors.New("HSHM header truncated")
	}
	hdrBytes := int(binary.LittleEndian.Uint32(r.data[8:12]))
	if hdrBytes < HSHMHeaderSize {
		hdrBytes = HSHMHeaderSize
	}
	slotCount := binary.LittleEndian.Uint32(r.data[12:16])
	slotCap := int(binary.LittleEndian.Uint32(r.data[16:20]))
	if slotCount == 0 || slotCap <= 0 {
		return nil, fmt.Errorf("invalid HSHM ring slots=%d cap=%d", slotCount, slotCap)
	}

	// Lock-free consistent read matching Rust FrameView::is_consistent()
	for attempt := 0; attempt < 3; attempt++ {
		seq1 := atomic.LoadUint64((*uint64)(unsafe.Pointer(&r.data[40])))
		pf := atomic.LoadUint32((*uint32)(unsafe.Pointer(&r.data[20])))
		w := int(atomic.LoadUint32((*uint32)(unsafe.Pointer(&r.data[24]))))
		h := int(atomic.LoadUint32((*uint32)(unsafe.Pointer(&r.data[28]))))
		stride := int(atomic.LoadUint32((*uint32)(unsafe.Pointer(&r.data[32]))))
		slot := atomic.LoadUint32((*uint32)(unsafe.Pointer(&r.data[36])))
		tsNs := atomic.LoadUint64((*uint64)(unsafe.Pointer(&r.data[48])))
		wpid := atomic.LoadUint32((*uint32)(unsafe.Pointer(&r.data[56])))
		flags := atomic.LoadUint32((*uint32)(unsafe.Pointer(&r.data[60])))

		if w <= 0 || h <= 0 || stride < w*4 {
			return nil, fmt.Errorf("invalid HSHM frame geometry %dx%d stride=%d (seq=%d)", w, h, stride, seq1)
		}
		slotIdx := int(slot % slotCount)
		off := hdrBytes + slotIdx*slotCap
		end := off + h*stride
		if end > len(r.data) {
			return nil, fmt.Errorf("HSHM slot %d out of bounds (%d > %d)", slotIdx, end, len(r.data))
		}
		pix := make([]byte, h*stride)
		copy(pix, r.data[off:end])
		seq2 := atomic.LoadUint64((*uint64)(unsafe.Pointer(&r.data[40])))
		if seq2-seq1 < uint64(slotCount-1) || attempt == 2 {
			return &FrameSnapshot{
				Magic:       "HSHM",
				Width:       w,
				Height:      h,
				Stride:      stride,
				Format:      pf,
				Seq:         seq1,
				TimestampNs: tsNs,
				WriterPID:   wpid,
				Flags:       flags,
				Pixels:      pix,
			}, nil
		}
	}
	return nil, errors.New("failed to read consistent HSHM frame")
}

// WriteHSHMFrame creates or updates a Rust-compatible 3-slot HSHM file (useful for tests/tools).
func WriteHSHMFrame(path string, w, h int, format uint32, activeSlot uint32, seq uint64, pixels []byte) error {
	stride := w * 4
	slotCap := ((h*stride + 16383) / 16384) * 16384
	if slotCap < 16384 {
		slotCap = 16384
	}
	total := HSHMHeaderSize + 3*slotCap
	buf := make([]byte, total)
	copy(buf[0:4], MagicHSHM)
	binary.LittleEndian.PutUint32(buf[4:8], 1)
	binary.LittleEndian.PutUint32(buf[8:12], HSHMHeaderSize)
	binary.LittleEndian.PutUint32(buf[12:16], 3)
	binary.LittleEndian.PutUint32(buf[16:20], uint32(slotCap))
	binary.LittleEndian.PutUint32(buf[20:24], format)
	binary.LittleEndian.PutUint32(buf[24:28], uint32(w))
	binary.LittleEndian.PutUint32(buf[28:32], uint32(h))
	binary.LittleEndian.PutUint32(buf[32:36], uint32(stride))
	binary.LittleEndian.PutUint32(buf[36:40], activeSlot%3)
	binary.LittleEndian.PutUint64(buf[40:48], seq)
	binary.LittleEndian.PutUint32(buf[56:60], uint32(os.Getpid()))
	binary.LittleEndian.PutUint32(buf[60:64], FlagWriterLive|FlagSkipJPEG)
	off := HSHMHeaderSize + int(activeSlot%3)*slotCap
	copy(buf[off:off+len(pixels)], pixels)
	return os.WriteFile(path, buf, 0o644)
}

// EncodePNG encodes a BGRA or RGBA FrameSnapshot to PNG bytes.
func (f *FrameSnapshot) EncodePNG() ([]byte, error) {
	if f == nil || f.Width <= 0 || f.Height <= 0 || len(f.Pixels) < f.Height*f.Stride {
		return nil, errors.New("invalid frame snapshot")
	}
	img := image.NewRGBA(image.Rect(0, 0, f.Width, f.Height))
	if f.Format == PixelFmtRGBA {
		for y := 0; y < f.Height; y++ {
			copy(img.Pix[y*img.Stride:y*img.Stride+f.Width*4], f.Pixels[y*f.Stride:y*f.Stride+f.Width*4])
		}
	} else {
		// BGRA8888 -> RGBA8888 with opaque alpha
		for y := 0; y < f.Height; y++ {
			srcRow := f.Pixels[y*f.Stride : y*f.Stride+f.Width*4]
			dstRow := img.Pix[y*img.Stride : y*img.Stride+f.Width*4]
			for x := 0; x < f.Width*4; x += 4 {
				dstRow[x+0] = srcRow[x+2]
				dstRow[x+1] = srcRow[x+1]
				dstRow[x+2] = srcRow[x+0]
				dstRow[x+3] = 255
			}
		}
	}
	var buf bytes.Buffer
	enc := png.Encoder{CompressionLevel: png.BestSpeed}
	if err := enc.Encode(&buf, img); err != nil {
		return nil, err
	}
	return buf.Bytes(), nil
}
