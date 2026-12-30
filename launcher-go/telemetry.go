package main

import (
	"context"
	"encoding/json"
	"errors"
	"os/exec"
	"strconv"
	"strings"
	"time"
)

// GPUReading is one nvidia-smi sample of the first GPU. A value the driver does not report is null.
type GPUReading struct {
	Load        *float64 `json:"load"`
	MemoryUsed  *float64 `json:"memory_used"`
	MemoryTotal *float64 `json:"memory_total"`
	Clock       *float64 `json:"clock"`
	Power       *float64 `json:"power"`
	Temperature *float64 `json:"temperature"`
}

const gpuQuery = "utilization.gpu,memory.used,memory.total,clocks.current.graphics,power.draw,temperature.gpu"

func parseGPU(output string) (GPUReading, error) {
	line, _, _ := strings.Cut(strings.TrimSpace(output), "\n")
	parts := strings.Split(line, ",")
	if len(parts) != 6 {
		return GPUReading{}, errors.New("unexpected nvidia-smi output")
	}
	values := make([]*float64, len(parts))
	for index, part := range parts {
		if number, err := strconv.ParseFloat(strings.TrimSpace(part), 64); err == nil {
			values[index] = &number
		}
	}
	return GPUReading{Load: values[0], MemoryUsed: values[1], MemoryTotal: values[2],
		Clock: values[3], Power: values[4], Temperature: values[5]}, nil
}

// Telemetry samples the GPU. It needs no worker and never touches the game.
func (app *App) Telemetry() (string, error) {
	ctx, cancel := context.WithTimeout(context.Background(), 3*time.Second)
	defer cancel()
	command := exec.CommandContext(ctx, "nvidia-smi", "--query-gpu="+gpuQuery, "--format=csv,noheader,nounits")
	configureWorkerProcess(command)
	output, err := command.Output()
	if err != nil {
		return "", errors.New("nvidia-smi is not available on this computer.")
	}
	reading, err := parseGPU(string(output))
	if err != nil {
		return "", err
	}
	encoded, err := json.Marshal(reading)
	return string(encoded), err
}
