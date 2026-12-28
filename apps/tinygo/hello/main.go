package main

import (
	"fmt"
	"os"
	"runtime"
)

func main() {
	host, _ := os.Hostname()
	fmt.Printf("hello from Go on %s: %s/%s, %d cores\n", host, runtime.GOOS, runtime.Compiler, runtime.NumCPU())
}
