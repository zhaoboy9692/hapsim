# hapsim v2 Go multi-process control plane (pure Go 1.25, CGO_ENABLED=0)
OUT ?= ../bin/hapsim

.PHONY: all build test linux-arm64 clean

all: build

build:
	@mkdir -p $(dir $(OUT))
	CGO_ENABLED=0 go build -trimpath -o $(OUT) ./cmd/hapsim

test:
	go test -v ./...
	go test -race ./...

linux-arm64:
	@mkdir -p ../bin
	CGO_ENABLED=0 GOOS=linux GOARCH=arm64 go build -trimpath -o ../bin/hapsim-linux-arm64 ./cmd/hapsim

clean:
	rm -f $(OUT) ../bin/hapsim-linux-arm64
