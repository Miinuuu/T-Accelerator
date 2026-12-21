`timescale 1ns/1ps

// Minimal full-width (512-bit) AXI4 slave memory model for public XSim tests.
// Decouples AW/W/B and AR/R channels, supports multi-beat INCR bursts, byte
// strobes, and multiple outstanding transactions with configurable latency.
module axi_mem_model #(
    parameter integer ID_W      = 4,
    parameter integer ADDR_W    = 64,
    parameter integer DATA_W    = 512,
    parameter logic [ADDR_W-1:0] BASE_ADDR = '0,
    parameter integer MEM_BYTES = 262144,
    parameter integer RD_LAT    = 8,
    parameter integer WR_LAT    = 4,
    parameter string  NAME      = "mem"
) (
    input  logic                 clk,
    input  logic                 rst_n,

    input  logic [ID_W-1:0]      s_axi_awid,
    input  logic [ADDR_W-1:0]    s_axi_awaddr,
    input  logic [7:0]           s_axi_awlen,
    input  logic [2:0]           s_axi_awsize,
    input  logic [1:0]           s_axi_awburst,
    input  logic                 s_axi_awvalid,
    output logic                 s_axi_awready,

    input  logic [DATA_W-1:0]    s_axi_wdata,
    input  logic [DATA_W/8-1:0]  s_axi_wstrb,
    input  logic                 s_axi_wlast,
    input  logic                 s_axi_wvalid,
    output logic                 s_axi_wready,

    output logic [ID_W-1:0]      s_axi_bid,
    output logic [1:0]           s_axi_bresp,
    output logic                 s_axi_bvalid,
    input  logic                 s_axi_bready,

    input  logic [ID_W-1:0]      s_axi_arid,
    input  logic [ADDR_W-1:0]    s_axi_araddr,
    input  logic [7:0]           s_axi_arlen,
    input  logic [2:0]           s_axi_arsize,
    input  logic [1:0]           s_axi_arburst,
    input  logic                 s_axi_arvalid,
    output logic                 s_axi_arready,

    output logic [ID_W-1:0]      s_axi_rid,
    output logic [DATA_W-1:0]    s_axi_rdata,
    output logic [1:0]           s_axi_rresp,
    output logic                 s_axi_rlast,
    output logic                 s_axi_rvalid,
    input  logic                 s_axi_rready
);
    localparam integer BYTES_PER_BEAT = DATA_W / 8;
    localparam integer BEAT_SHIFT     = $clog2(BYTES_PER_BEAT);
    localparam integer NUM_BEATS      = MEM_BYTES / BYTES_PER_BEAT;

    logic [DATA_W-1:0] mem [0:NUM_BEATS-1];

    typedef struct packed {
        logic [ID_W-1:0]   id;
        logic [ADDR_W-1:0] addr;
        logic [7:0]        len;
        logic [2:0]        size;
        logic [1:0]        burst;
    } ax_req_t;

    typedef struct packed {
        logic [DATA_W-1:0]   data;
        logic [BYTES_PER_BEAT-1:0] strb;
        logic                last;
    } w_beat_t;

    typedef struct packed {
        logic [ID_W-1:0] id;
        integer          ready_cycle;
    } b_rsp_t;

    typedef struct packed {
        logic [ID_W-1:0]   id;
        logic [DATA_W-1:0] data;
        logic              last;
        integer            ready_cycle;
    } r_beat_t;

    ax_req_t aw_q[$];
    w_beat_t w_q[$];
    b_rsp_t  b_q[$];
    r_beat_t r_q[$];

    integer cyc;
    integer idx;

    initial begin
        for (idx = 0; idx < NUM_BEATS; idx = idx + 1)
            mem[idx] = '0;
    end

    assign s_axi_awready = rst_n && (aw_q.size() < 64);
    assign s_axi_wready  = rst_n && (w_q.size() < 512);
    assign s_axi_arready = rst_n && (r_q.size() < 1024);

    function automatic integer check_and_index(input logic [ADDR_W-1:0] addr, input string dir);
        logic [ADDR_W-1:0] off;
        begin
            if (addr < BASE_ADDR || (addr - BASE_ADDR) >= MEM_BYTES) begin
                $fatal(1, "[%s] AXI %s address out of range: 0x%016h (base=0x%016h bytes=%0d)",
                       NAME, dir, addr, BASE_ADDR, MEM_BYTES);
            end
            off = addr - BASE_ADDR;
            return integer'(off >> BEAT_SHIFT);
        end
    endfunction

    task automatic write_byte(input integer offset, input logic [7:0] val);
        integer beat;
        integer lane;
        begin
            if (offset < 0 || offset >= MEM_BYTES)
                $fatal(1, "[%s] write_byte out of range: %0d", NAME, offset);
            beat = offset >> BEAT_SHIFT;
            lane = offset & (BYTES_PER_BEAT - 1);
            mem[beat][lane*8 +: 8] = val;
        end
    endtask

    function automatic logic [7:0] read_byte(input integer offset);
        integer beat;
        integer lane;
        begin
            if (offset < 0 || offset >= MEM_BYTES)
                $fatal(1, "[%s] read_byte out of range: %0d", NAME, offset);
            beat = offset >> BEAT_SHIFT;
            lane = offset & (BYTES_PER_BEAT - 1);
            return mem[beat][lane*8 +: 8];
        end
    endfunction

    task automatic write_u64(input integer offset, input logic [63:0] val);
        integer b;
        begin
            for (b = 0; b < 8; b = b + 1)
                write_byte(offset + b, val[b*8 +: 8]);
        end
    endtask

    function automatic logic [63:0] read_u64(input integer offset);
        logic [63:0] val;
        integer b;
        begin
            val = '0;
            for (b = 0; b < 8; b = b + 1)
                val[b*8 +: 8] = read_byte(offset + b);
            return val;
        end
    endfunction

    // Process accepted AW/W/AR requests and drive B/R responses.
    always @(posedge clk) begin
        if (!rst_n) begin
            cyc          <= 0;
            aw_q.delete();
            w_q.delete();
            b_q.delete();
            r_q.delete();
            s_axi_bvalid <= 1'b0;
            s_axi_bid    <= '0;
            s_axi_bresp  <= 2'b00;
            s_axi_rvalid <= 1'b0;
            s_axi_rid    <= '0;
            s_axi_rdata  <= '0;
            s_axi_rresp  <= 2'b00;
            s_axi_rlast  <= 1'b0;
        end else begin
            cyc <= cyc + 1;

            if (s_axi_awvalid && s_axi_awready) begin
                ax_req_t req;
                if (s_axi_awlen != 8'd0 && s_axi_awburst != 2'b01)
                    $fatal(1, "[%s] Unsupported AWBURST=%b for AWLEN=%0d", NAME, s_axi_awburst, s_axi_awlen);
                req.id    = s_axi_awid;
                req.addr  = s_axi_awaddr;
                req.len   = s_axi_awlen;
                req.size  = s_axi_awsize;
                req.burst = s_axi_awburst;
                aw_q.push_back(req);
            end

            if (s_axi_wvalid && s_axi_wready) begin
                w_beat_t wb;
                wb.data = s_axi_wdata;
                wb.strb = s_axi_wstrb;
                wb.last = s_axi_wlast;
                w_q.push_back(wb);
            end

            // Commit one complete write burst whenever AW and all its W beats are queued.
            if (aw_q.size() > 0) begin
                integer nbeats;
                nbeats = integer'(aw_q[0].len) + 1;
                if (w_q.size() >= nbeats) begin
                    ax_req_t req;
                    integer bi;
                    integer step_bytes;
                    b_rsp_t br;
                    req = aw_q.pop_front();
                    step_bytes = (1 << integer'(req.size));
                    for (bi = 0; bi < nbeats; bi = bi + 1) begin
                        w_beat_t wb;
                        logic [ADDR_W-1:0] baddr;
                        integer line_idx;
                        integer byte_i;
                        wb = w_q.pop_front();
                        if (bi == nbeats - 1 && !wb.last)
                            $fatal(1, "[%s] Missing WLAST on final beat (id=%0d len=%0d)", NAME, req.id, req.len);
                        if (bi != nbeats - 1 && wb.last)
                            $fatal(1, "[%s] Early WLAST on beat %0d/%0d (id=%0d)", NAME, bi, nbeats, req.id);
                        baddr = req.addr + bi * step_bytes;
                        line_idx = check_and_index(baddr, "WR");
                        for (byte_i = 0; byte_i < BYTES_PER_BEAT; byte_i = byte_i + 1) begin
                            if (wb.strb[byte_i])
                                mem[line_idx][byte_i*8 +: 8] = wb.data[byte_i*8 +: 8];
                        end
                    end
                    br.id = req.id;
                    br.ready_cycle = cyc + WR_LAT;
                    b_q.push_back(br);
                end
            end

            if (s_axi_arvalid && s_axi_arready) begin
                integer nbeats;
                integer bi;
                integer step_bytes;
                if (s_axi_arlen != 8'd0 && s_axi_arburst != 2'b01)
                    $fatal(1, "[%s] Unsupported ARBURST=%b for ARLEN=%0d", NAME, s_axi_arburst, s_axi_arlen);
                nbeats = integer'(s_axi_arlen) + 1;
                step_bytes = (1 << integer'(s_axi_arsize));
                for (bi = 0; bi < nbeats; bi = bi + 1) begin
                    r_beat_t rb;
                    logic [ADDR_W-1:0] baddr;
                    integer line_idx;
                    baddr = s_axi_araddr + bi * step_bytes;
                    line_idx = check_and_index(baddr, "RD");
                    rb.id          = s_axi_arid;
                    rb.data        = mem[line_idx];
                    rb.last        = (bi == nbeats - 1);
                    rb.ready_cycle = cyc + RD_LAT + bi;
                    r_q.push_back(rb);
                end
            end

            // Drive B channel.
            if (s_axi_bvalid && s_axi_bready) begin
                s_axi_bvalid <= 1'b0;
                s_axi_bid    <= '0;
                s_axi_bresp  <= 2'b00;
            end
            if ((!s_axi_bvalid || s_axi_bready) && b_q.size() > 0 && b_q[0].ready_cycle <= cyc) begin
                b_rsp_t br;
                br = b_q.pop_front();
                s_axi_bvalid <= 1'b1;
                s_axi_bid    <= br.id;
                s_axi_bresp  <= 2'b00;
            end

            // Drive R channel (zero data whenever rvalid is low).
            if (s_axi_rvalid && s_axi_rready) begin
                s_axi_rvalid <= 1'b0;
                s_axi_rid    <= '0;
                s_axi_rdata  <= '0;
                s_axi_rresp  <= 2'b00;
                s_axi_rlast  <= 1'b0;
            end
            if ((!s_axi_rvalid || s_axi_rready) && r_q.size() > 0 && r_q[0].ready_cycle <= cyc) begin
                r_beat_t rb;
                rb = r_q.pop_front();
                s_axi_rvalid <= 1'b1;
                s_axi_rid    <= rb.id;
                s_axi_rdata  <= rb.data;
                s_axi_rresp  <= 2'b00;
                s_axi_rlast  <= rb.last;
            end
        end
    end
endmodule
