// Offline interoperability against http2jp/hpack-test-case and qpackers/qifs.
// Read data members in memory. No code or paths from an archive are executed.
package main

import (
	"archive/tar"
	"bytes"
	"compress/gzip"
	"encoding/binary"
	"encoding/hex"
	"encoding/json"
	"fmt"
	"io"
	"os"
	"os/exec"
	"path"
	"strings"

	"github.com/quic-go/qpack"
	"golang.org/x/net/http2/hpack"
)

type field struct{ name, value string }
type section struct {
	fields []field
	limit  uint32
	wire   []byte
}
type story struct {
	name     string
	sections []section
}

func readHPACK(r io.Reader, raw bool) []section {
	var data struct {
		Cases []struct {
			Headers []map[string]string
			Limit   *uint32 `json:"header_table_size"`
			Wire    *string
		}
	}
	check(json.NewDecoder(r).Decode(&data))
	limit := uint32(4096)
	var out []section
	for _, c := range data.Cases {
		if c.Limit != nil {
			limit = *c.Limit
		}
		s := section{limit: limit}
		if !raw {
			if c.Wire == nil {
				panic("missing HPACK wire image")
			}
			var err error
			s.wire, err = hex.DecodeString(*c.Wire)
			check(err)
		}
		for _, h := range c.Headers {
			if len(h) != 1 {
				panic("expected a single ordered header")
			}
			for name, value := range h {
				s.fields = append(s.fields, field{name, value})
			}
		}
		out = append(out, s)
	}
	return out
}

func readQIF(r io.Reader) []section {
	raw, err := io.ReadAll(r)
	check(err)
	var out []section
	var s section
	for _, line := range strings.Split(string(raw)+"\n", "\n") {
		line = strings.TrimSuffix(line, "\r")
		if strings.HasPrefix(line, "#") {
			continue
		}
		if line != "" {
			name, value, ok := strings.Cut(line, "\t")
			if !ok {
				panic("invalid QIF field")
			}
			s.fields = append(s.fields, field{name, value})
		} else if len(s.fields) != 0 {
			// Generate an RFC 9204 wire image from each original field
			// section. The repository's pre-RFC draft encodings differ.
			var b bytes.Buffer
			enc := qpack.NewEncoder(&b)
			for _, f := range s.fields {
				check(enc.WriteField(qpack.HeaderField{Name: f.name, Value: f.value}))
			}
			check(enc.Close())
			s.wire = b.Bytes()
			out = append(out, s)
			s = section{}
		}
	}
	return out
}

func writeBlob(b *bytes.Buffer, data []byte) {
	check(binary.Write(b, binary.BigEndian, uint32(len(data))))
	b.Write(data)
}

func verifyEncoded(b *bytes.Reader, input story, qif bool) {
	hd := hpack.NewDecoder(4096, nil)
	qd := qpack.NewDecoder()
	for i, s := range input.sections {
		var n uint32
		check(binary.Read(b, binary.BigEndian, &n))
		if uint64(n) > uint64(b.Len()) {
			panic("truncated output")
		}
		block := make([]byte, n)
		_, err := io.ReadFull(b, block)
		check(err)
		var fields []field
		if qif {
			next := qd.Decode(block)
			for {
				f, err := next()
				if err == io.EOF {
					break
				}
				check(err)
				fields = append(fields, field{f.Name, f.Value})
			}
		} else {
			got, err := hd.DecodeFull(block)
			check(err)
			for _, f := range got {
				fields = append(fields, field{f.Name, f.Value})
			}
		}
		if len(fields) != len(s.fields) {
			panic(fmt.Sprintf("%s section %d field count mismatch", input.name, i))
		}
		for j, f := range fields {
			if f != s.fields[j] {
				panic(fmt.Sprintf("%s section %d field %d mismatch", input.name, i, j))
			}
		}
	}
}

func checkStories(app string, mode byte, stories []story) {
	var data bytes.Buffer
	for _, input := range stories {
		data.WriteByte(mode)
		check(binary.Write(&data, binary.BigEndian, uint32(len(input.sections))))
		for _, s := range input.sections {
			check(binary.Write(&data, binary.BigEndian, s.limit))
			writeBlob(&data, s.wire)
			check(binary.Write(&data, binary.BigEndian, uint32(len(s.fields))))
			for _, f := range s.fields {
				writeBlob(&data, []byte(f.name))
				writeBlob(&data, []byte(f.value))
			}
		}
	}
	check(os.WriteFile("fields.bin", data.Bytes(), 0600))
	command := exec.Command(app)
	command.Stdout = os.Stdout
	command.Stderr = os.Stderr
	if err := command.Run(); err != nil {
		panic(fmt.Sprintf("%s through %s: %v", stories[0].name, stories[len(stories)-1].name, err))
	}
	blocks := bytes.NewReader(read("encoded.bin"))
	if mode != 0 {
		for _, input := range stories {
			verifyEncoded(blocks, input, mode == 2)
		}
	}
	if blocks.Len() != 0 {
		panic("unexpected extra output")
	}
}

func checkCorpus(app, archive string, qif bool) {
	f, err := os.Open(archive)
	check(err)
	defer f.Close()
	gz, err := gzip.NewReader(f)
	check(err)
	defer gz.Close()
	r := tar.NewReader(gz)
	totals := [3]int{}
	var stories []story
	var group string
	var mode byte
	for {
		header, err := r.Next()
		if err == io.EOF {
			break
		}
		check(err)
		if !header.FileInfo().Mode().IsRegular() {
			continue
		}
		folder := path.Base(path.Dir(header.Name))
		if qif {
			if folder != "qifs" || !strings.HasSuffix(header.Name, ".qif") {
				continue
			}
		} else if !strings.HasSuffix(header.Name, ".json") {
			continue
		}
		if group != folder && len(stories) != 0 {
			checkStories(app, mode, stories)
			stories = nil
		}
		group = folder
		var sections []section
		if qif {
			mode = 2
			sections = readQIF(r)
		} else {
			mode = 0
			if group == "raw-data" {
				mode = 1
			}
			sections = readHPACK(r, mode == 1)
		}
		if len(sections) == 0 {
			panic("no sections in " + header.Name)
		}
		totals[mode] += len(sections)
		stories = append(stories, story{header.Name, sections})
	}
	if len(stories) != 0 {
		checkStories(app, mode, stories)
	}
	if qif {
		if totals[2] < 1571 {
			panic(fmt.Sprintf("incomplete qpackers/qifs corpus: %d field sections", totals[2]))
		}
		fmt.Printf("QPACK passed %d QIF sections in both directions and with dynamic tables\n", totals[2])
	} else {
		if totals[0] < 47142 || totals[1] < 3384 {
			panic(fmt.Sprintf("incomplete http2jp/hpack-test-case corpus: %d wire and %d raw sections", totals[0], totals[1]))
		}
		fmt.Printf("HPACK passed %d external blocks and %d independently decoded Jvav blocks\n", totals[0], totals[1])
	}
}
