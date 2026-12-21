`timescale 1ns/1ps

// End-to-end black-box XSim testbench running the full attention_selftest
// ring kit against the encrypted T-Accelerator kernel top (no internal probing).
module t_accel_selftest_tb;
    localparam integer S_AXI_ADDR_WIDTH = 16;
    localparam integer S_AXI_DATA_WIDTH = 32;

    localparam logic [63:0] DDR_BASE  = 64'h0000_0000_1000_0000;
    localparam integer      DDR_BYTES = 262144;
    localparam logic [63:0] WIN_BASE  = 64'h0000_0000_2000_0000;
    localparam integer      WIN_BYTES = 65536;

    localparam integer REC0_OFF       = 0;
    localparam integer RING0_OFF      = 20480;
    localparam integer RING0_ENTRIES  = 1024;
    localparam integer CALL_OFF       = RING0_OFF + RING0_ENTRIES * 8;
    localparam integer DIRECT_LIMIT   = 64;

    localparam [S_AXI_ADDR_WIDTH-1:0] REG_KRNL_STATUS       = 16'h001c;
    localparam [S_AXI_ADDR_WIDTH-1:0] REG_ENGINE_STATE_ID   = 16'h0024;
    localparam [S_AXI_ADDR_WIDTH-1:0] REG_SEQ_ID            = 16'h5800;
    localparam [S_AXI_ADDR_WIDTH-1:0] REG_SEQ_CTRL          = 16'h5804;
    localparam [S_AXI_ADDR_WIDTH-1:0] REG_SEQ_STATUS        = 16'h5808;
    localparam [S_AXI_ADDR_WIDTH-1:0] REG_SEQ_ERR           = 16'h580c;
    localparam [S_AXI_ADDR_WIDTH-1:0] REG_SEQ_ERR_PC        = 16'h5810;
    localparam [S_AXI_ADDR_WIDTH-1:0] REG_SEQ_ERR_INFO      = 16'h581c;
    localparam [S_AXI_ADDR_WIDTH-1:0] REG_SEQ_OWNER         = 16'h5820;
    localparam [S_AXI_ADDR_WIDTH-1:0] REG_SEQ_WDOG          = 16'h5824;
    localparam [S_AXI_ADDR_WIDTH-1:0] REG_SEQ_WIN_BASE_LO   = 16'h5834;
    localparam [S_AXI_ADDR_WIDTH-1:0] REG_SEQ_WIN_BASE_HI   = 16'h5838;
    localparam [S_AXI_ADDR_WIDTH-1:0] REG_SEQ_WIN_SIZE      = 16'h583c;
    localparam [S_AXI_ADDR_WIDTH-1:0] REG_SEQ_S0_RING_LO    = 16'h5840;
    localparam [S_AXI_ADDR_WIDTH-1:0] REG_SEQ_S0_RING_HI    = 16'h5844;
    localparam [S_AXI_ADDR_WIDTH-1:0] REG_SEQ_S0_RING_SIZE  = 16'h5848;
    localparam [S_AXI_ADDR_WIDTH-1:0] REG_SEQ_S0_RING_TAIL  = 16'h584c;
    localparam [S_AXI_ADDR_WIDTH-1:0] REG_SEQ_S0_RING_HEAD  = 16'h5850;
    localparam [S_AXI_ADDR_WIDTH-1:0] REG_SEQ_S0_NOTIFY_LO  = 16'h5854;
    localparam [S_AXI_ADDR_WIDTH-1:0] REG_SEQ_S0_NOTIFY_HI  = 16'h5858;
    localparam [S_AXI_ADDR_WIDTH-1:0] REG_SEQ_S0_RETIRED    = 16'h585c;

    localparam [31:0] EXPECT_ENGINE_ID = 32'h47525331; // "GRS1"
    localparam [31:0] EXPECT_SEQ_ID    = 32'h53455131; // "SEQ1"
    localparam [31:0] SEQ_OWNER_1STRM  = 32'h000007f9;
    localparam [31:0] GR_ALL_MASK      = 32'h00003fff;
    localparam [31:0] OP_CALL          = 32'h0000000c;
    localparam [31:0] SENTINEL_FIRST   = 32'ha5a5a5a5;
    localparam [31:0] SENTINEL_LAST    = 32'h5a5a5a5a;

    logic ap_clk = 1'b0;
    logic ap_rst_n = 1'b0;
    always #1.666 ap_clk = ~ap_clk;

    logic [S_AXI_ADDR_WIDTH-1:0]   s_axi_control_awaddr  = '0;
    logic                          s_axi_control_awvalid = 1'b0;
    wire                           s_axi_control_awready;
    logic [S_AXI_DATA_WIDTH-1:0]   s_axi_control_wdata   = '0;
    logic [S_AXI_DATA_WIDTH/8-1:0] s_axi_control_wstrb   = '0;
    logic                          s_axi_control_wvalid  = 1'b0;
    wire                           s_axi_control_wready;
    wire  [1:0]                    s_axi_control_bresp;
    wire                           s_axi_control_bvalid;
    logic                          s_axi_control_bready  = 1'b1;
    logic [S_AXI_ADDR_WIDTH-1:0]   s_axi_control_araddr  = '0;
    logic                          s_axi_control_arvalid = 1'b0;
    wire                           s_axi_control_arready;
    wire  [S_AXI_DATA_WIDTH-1:0]   s_axi_control_rdata;
    wire  [1:0]                    s_axi_control_rresp;
    wire                           s_axi_control_rvalid;
    logic                          s_axi_control_rready  = 1'b1;

    wire [3:0]   m01_axi_awid, m01_axi_bid, m01_axi_arid, m01_axi_rid;
    wire [63:0]  m01_axi_awaddr, m01_axi_araddr;
    wire [7:0]   m01_axi_awlen, m01_axi_arlen;
    wire [1:0]   m01_axi_awburst, m01_axi_arburst, m01_axi_bresp, m01_axi_rresp;
    wire [2:0]   m01_axi_awsize, m01_axi_arsize;
    wire         m01_axi_awvalid, m01_axi_awready;
    wire [511:0] m01_axi_wdata, m01_axi_rdata;
    wire [63:0]  m01_axi_wstrb;
    wire         m01_axi_wlast, m01_axi_wvalid, m01_axi_wready;
    wire         m01_axi_bvalid, m01_axi_bready;
    wire         m01_axi_arvalid, m01_axi_arready;
    wire         m01_axi_rlast, m01_axi_rvalid, m01_axi_rready;

    wire [0:0]   mhost_axi_awid, mhost_axi_bid, mhost_axi_arid, mhost_axi_rid;
    wire [63:0]  mhost_axi_awaddr, mhost_axi_araddr;
    wire [7:0]   mhost_axi_awlen, mhost_axi_arlen;
    wire [1:0]   mhost_axi_awburst, mhost_axi_arburst, mhost_axi_bresp, mhost_axi_rresp;
    wire [2:0]   mhost_axi_awsize, mhost_axi_arsize;
    wire         mhost_axi_awvalid, mhost_axi_awready;
    wire [511:0] mhost_axi_wdata, mhost_axi_rdata;
    wire [63:0]  mhost_axi_wstrb;
    wire         mhost_axi_wlast, mhost_axi_wvalid, mhost_axi_wready;
    wire         mhost_axi_bvalid, mhost_axi_bready;
    wire         mhost_axi_arvalid, mhost_axi_arready;
    wire         mhost_axi_rlast, mhost_axi_rvalid, mhost_axi_rready;

    wire interrupt;

    tiaccel_top dut (
        .ap_clk                (ap_clk),
        .ap_rst_n              (ap_rst_n),
        .s_axi_control_awaddr  (s_axi_control_awaddr),
        .s_axi_control_awvalid (s_axi_control_awvalid),
        .s_axi_control_awready (s_axi_control_awready),
        .s_axi_control_wdata   (s_axi_control_wdata),
        .s_axi_control_wstrb   (s_axi_control_wstrb),
        .s_axi_control_wvalid  (s_axi_control_wvalid),
        .s_axi_control_wready  (s_axi_control_wready),
        .s_axi_control_bresp   (s_axi_control_bresp),
        .s_axi_control_bvalid  (s_axi_control_bvalid),
        .s_axi_control_bready  (s_axi_control_bready),
        .s_axi_control_araddr  (s_axi_control_araddr),
        .s_axi_control_arvalid (s_axi_control_arvalid),
        .s_axi_control_arready (s_axi_control_arready),
        .s_axi_control_rdata   (s_axi_control_rdata),
        .s_axi_control_rresp   (s_axi_control_rresp),
        .s_axi_control_rvalid  (s_axi_control_rvalid),
        .s_axi_control_rready  (s_axi_control_rready),

        .m01_axi_awid          (m01_axi_awid),
        .m01_axi_awaddr        (m01_axi_awaddr),
        .m01_axi_awlen         (m01_axi_awlen),
        .m01_axi_awburst       (m01_axi_awburst),
        .m01_axi_awsize        (m01_axi_awsize),
        .m01_axi_awvalid       (m01_axi_awvalid),
        .m01_axi_awready       (m01_axi_awready),
        .m01_axi_wdata         (m01_axi_wdata),
        .m01_axi_wstrb         (m01_axi_wstrb),
        .m01_axi_wlast         (m01_axi_wlast),
        .m01_axi_wvalid        (m01_axi_wvalid),
        .m01_axi_wready        (m01_axi_wready),
        .m01_axi_bid           (m01_axi_bid),
        .m01_axi_bresp         (m01_axi_bresp),
        .m01_axi_bvalid        (m01_axi_bvalid),
        .m01_axi_bready        (m01_axi_bready),
        .m01_axi_arid          (m01_axi_arid),
        .m01_axi_araddr        (m01_axi_araddr),
        .m01_axi_arlen         (m01_axi_arlen),
        .m01_axi_arburst       (m01_axi_arburst),
        .m01_axi_arsize        (m01_axi_arsize),
        .m01_axi_arvalid       (m01_axi_arvalid),
        .m01_axi_arready       (m01_axi_arready),
        .m01_axi_rid           (m01_axi_rid),
        .m01_axi_rdata         (m01_axi_rdata),
        .m01_axi_rresp         (m01_axi_rresp),
        .m01_axi_rlast         (m01_axi_rlast),
        .m01_axi_rvalid        (m01_axi_rvalid),
        .m01_axi_rready        (m01_axi_rready),

        .mhost_axi_awid        (mhost_axi_awid),
        .mhost_axi_awaddr      (mhost_axi_awaddr),
        .mhost_axi_awlen       (mhost_axi_awlen),
        .mhost_axi_awburst     (mhost_axi_awburst),
        .mhost_axi_awsize      (mhost_axi_awsize),
        .mhost_axi_awvalid     (mhost_axi_awvalid),
        .mhost_axi_awready     (mhost_axi_awready),
        .mhost_axi_wdata       (mhost_axi_wdata),
        .mhost_axi_wstrb       (mhost_axi_wstrb),
        .mhost_axi_wlast       (mhost_axi_wlast),
        .mhost_axi_wvalid      (mhost_axi_wvalid),
        .mhost_axi_wready      (mhost_axi_wready),
        .mhost_axi_bid         (mhost_axi_bid),
        .mhost_axi_bresp       (mhost_axi_bresp),
        .mhost_axi_bvalid      (mhost_axi_bvalid),
        .mhost_axi_bready      (mhost_axi_bready),
        .mhost_axi_arid        (mhost_axi_arid),
        .mhost_axi_araddr      (mhost_axi_araddr),
        .mhost_axi_arlen       (mhost_axi_arlen),
        .mhost_axi_arburst     (mhost_axi_arburst),
        .mhost_axi_arsize      (mhost_axi_arsize),
        .mhost_axi_arvalid     (mhost_axi_arvalid),
        .mhost_axi_arready     (mhost_axi_arready),
        .mhost_axi_rid         (mhost_axi_rid),
        .mhost_axi_rdata       (mhost_axi_rdata),
        .mhost_axi_rresp       (mhost_axi_rresp),
        .mhost_axi_rlast       (mhost_axi_rlast),
        .mhost_axi_rvalid      (mhost_axi_rvalid),
        .mhost_axi_rready      (mhost_axi_rready),

        .interrupt             (interrupt)
    );

    axi_mem_model #(
        .ID_W(4), .ADDR_W(64), .DATA_W(512),
        .BASE_ADDR(DDR_BASE), .MEM_BYTES(DDR_BYTES),
        .RD_LAT(10), .WR_LAT(4), .NAME("ddr")
    ) u_ddr_mem (
        .clk(ap_clk), .rst_n(ap_rst_n),
        .s_axi_awid(m01_axi_awid), .s_axi_awaddr(m01_axi_awaddr),
        .s_axi_awlen(m01_axi_awlen), .s_axi_awsize(m01_axi_awsize),
        .s_axi_awburst(m01_axi_awburst), .s_axi_awvalid(m01_axi_awvalid),
        .s_axi_awready(m01_axi_awready),
        .s_axi_wdata(m01_axi_wdata), .s_axi_wstrb(m01_axi_wstrb),
        .s_axi_wlast(m01_axi_wlast), .s_axi_wvalid(m01_axi_wvalid),
        .s_axi_wready(m01_axi_wready),
        .s_axi_bid(m01_axi_bid), .s_axi_bresp(m01_axi_bresp),
        .s_axi_bvalid(m01_axi_bvalid), .s_axi_bready(m01_axi_bready),
        .s_axi_arid(m01_axi_arid), .s_axi_araddr(m01_axi_araddr),
        .s_axi_arlen(m01_axi_arlen), .s_axi_arsize(m01_axi_arsize),
        .s_axi_arburst(m01_axi_arburst), .s_axi_arvalid(m01_axi_arvalid),
        .s_axi_arready(m01_axi_arready),
        .s_axi_rid(m01_axi_rid), .s_axi_rdata(m01_axi_rdata),
        .s_axi_rresp(m01_axi_rresp), .s_axi_rlast(m01_axi_rlast),
        .s_axi_rvalid(m01_axi_rvalid), .s_axi_rready(m01_axi_rready)
    );

    axi_mem_model #(
        .ID_W(1), .ADDR_W(64), .DATA_W(512),
        .BASE_ADDR(WIN_BASE), .MEM_BYTES(WIN_BYTES),
        .RD_LAT(4), .WR_LAT(2), .NAME("host")
    ) u_host_mem (
        .clk(ap_clk), .rst_n(ap_rst_n),
        .s_axi_awid(mhost_axi_awid), .s_axi_awaddr(mhost_axi_awaddr),
        .s_axi_awlen(mhost_axi_awlen), .s_axi_awsize(mhost_axi_awsize),
        .s_axi_awburst(mhost_axi_awburst), .s_axi_awvalid(mhost_axi_awvalid),
        .s_axi_awready(mhost_axi_awready),
        .s_axi_wdata(mhost_axi_wdata), .s_axi_wstrb(mhost_axi_wstrb),
        .s_axi_wlast(mhost_axi_wlast), .s_axi_wvalid(mhost_axi_wvalid),
        .s_axi_wready(mhost_axi_wready),
        .s_axi_bid(mhost_axi_bid), .s_axi_bresp(mhost_axi_bresp),
        .s_axi_bvalid(mhost_axi_bvalid), .s_axi_bready(mhost_axi_bready),
        .s_axi_arid(mhost_axi_arid), .s_axi_araddr(mhost_axi_araddr),
        .s_axi_arlen(mhost_axi_arlen), .s_axi_arsize(mhost_axi_arsize),
        .s_axi_arburst(mhost_axi_arburst), .s_axi_arvalid(mhost_axi_arvalid),
        .s_axi_arready(mhost_axi_arready),
        .s_axi_rid(mhost_axi_rid), .s_axi_rdata(mhost_axi_rdata),
        .s_axi_rresp(mhost_axi_rresp), .s_axi_rlast(mhost_axi_rlast),
        .s_axi_rvalid(mhost_axi_rvalid), .s_axi_rready(mhost_axi_rready)
    );

    task automatic axil_read(input [S_AXI_ADDR_WIDTH-1:0] addr, output [31:0] data);
        int timeout;
        begin
            @(posedge ap_clk);
            s_axi_control_araddr  <= addr;
            s_axi_control_arvalid <= 1'b1;
            timeout = 0;
            do begin
                @(posedge ap_clk);
                timeout++;
                if (timeout > 200) $fatal(1, "AXI-Lite AR timeout at 0x%04h", addr);
            end while (!s_axi_control_arready);
            s_axi_control_arvalid <= 1'b0;

            timeout = 0;
            while (!s_axi_control_rvalid) begin
                @(posedge ap_clk);
                timeout++;
                if (timeout > 200) $fatal(1, "AXI-Lite R timeout at 0x%04h", addr);
            end
            if (s_axi_control_rresp !== 2'b00)
                $fatal(1, "AXI-Lite RRESP error %b at 0x%04h", s_axi_control_rresp, addr);
            data = s_axi_control_rdata;
        end
    endtask

    task automatic axil_write(input [S_AXI_ADDR_WIDTH-1:0] addr, input [31:0] data);
        int timeout;
        bit aw_done, w_done;
        begin
            @(posedge ap_clk);
            s_axi_control_awaddr  <= addr;
            s_axi_control_awvalid <= 1'b1;
            s_axi_control_wdata   <= data;
            s_axi_control_wstrb   <= 4'hf;
            s_axi_control_wvalid  <= 1'b1;
            aw_done = 0;
            w_done  = 0;
            timeout = 0;
            while (!(aw_done && w_done)) begin
                @(posedge ap_clk);
                if (!aw_done && s_axi_control_awready) begin
                    aw_done = 1;
                    s_axi_control_awvalid <= 1'b0;
                end
                if (!w_done && s_axi_control_wready) begin
                    w_done = 1;
                    s_axi_control_wvalid <= 1'b0;
                end
                timeout++;
                if (timeout > 200) $fatal(1, "AXI-Lite AW/W timeout at 0x%04h", addr);
            end

            timeout = 0;
            while (!s_axi_control_bvalid) begin
                @(posedge ap_clk);
                timeout++;
                if (timeout > 200) $fatal(1, "AXI-Lite B timeout at 0x%04h", addr);
            end
            if (s_axi_control_bresp !== 2'b00)
                $fatal(1, "AXI-Lite BRESP error %b at 0x%04h", s_axi_control_bresp, addr);
        end
    endtask

    function automatic logic [63:0] seq_word(
        input [31:0] op,
        input [31:0] arg,
        input [31:0] addr,
        input [31:0] imm
    );
        return {imm, addr[15:0], arg[7:0], op[7:0]};
    endfunction

    task automatic poison_record();
        begin
            u_host_mem.write_u64(REC0_OFF + 0,  {SENTINEL_FIRST, SENTINEL_FIRST});
            u_host_mem.write_u64(REC0_OFF + 8,  64'd0);
            u_host_mem.write_u64(REC0_OFF + 56, {SENTINEL_LAST, SENTINEL_LAST});
        end
    endtask

    logic [31:0] val;
    logic [31:0] tail0, head0;
    logic [31:0] last_seq;
    bit          have_seq;

    integer fd, rc;
    integer is_poll;
    logic [31:0] p_addr, p_mask, p_val;
    integer num_segs, s_idx, s_len, wi;
    logic [63:0] seg_words [0:4095];
    integer words_fd;
    integer checks_fd, dump_fd, exp_fd;
    integer ck_off, ck_bytes, total_bytes, bad_bytes, failed_checks, check_count;
    integer bi;
    logic [7:0] got_b, exp_b;
    string ck_name;

    initial begin
        // Preload poisoned DDR image exported by sim/run_xsim.py.
        $readmemh("ddr_init.hex", u_ddr_mem.mem);

        repeat (20) @(posedge ap_clk);
        ap_rst_n = 1'b1;
        repeat (20) @(posedge ap_clk);

        if (interrupt !== 1'b0) $fatal(1, "Idle interrupt asserted after reset");
        axil_read(REG_ENGINE_STATE_ID, val);
        if (val !== EXPECT_ENGINE_ID)
            $fatal(1, "Unexpected ENGINE_STATE_ID: 0x%08h", val);
        axil_read(REG_SEQ_ID, val);
        if (val !== EXPECT_SEQ_ID)
            $fatal(1, "Unexpected SEQ_ID: 0x%08h", val);
        axil_read(REG_SEQ_ERR, val);
        if (val !== 32'd0)
            $fatal(1, "Unexpected non-zero SEQ_ERR: 0x%08h", val);
        axil_read(REG_SEQ_WDOG, val);
        if (val === 32'd0 || ^val === 1'bx)
            $fatal(1, "Invalid SEQ_WDOG: 0x%08h", val);
        axil_read(REG_SEQ_STATUS, val);
        if ((val & 32'h0000_0277) !== 32'd0 || val[8] !== 1'b1)
            $fatal(1, "Sequencer not clean/quiescent: 0x%08h", val);

        // Run MMIO preamble (XDA LUT profile loads, MIC arbitration).
        fd = $fopen("preamble.txt", "r");
        if (fd == 0) $fatal(1, "Cannot open preamble.txt");
        while (!$feof(fd)) begin
            rc = $fscanf(fd, "%d %h %h %h\n", is_poll, p_addr, p_mask, p_val);
            if (rc == 4) begin
                if (is_poll == 0) begin
                    axil_write(p_addr[15:0], p_val);
                end else begin
                    int poll_t;
                    poll_t = 0;
                    do begin
                        axil_read(p_addr[15:0], val);
                        poll_t++;
                        if (poll_t > 2000)
                            $fatal(1, "Preamble poll timeout addr=0x%04h mask=0x%08h want=0x%08h got=0x%08h",
                                   p_addr[15:0], p_mask, p_val, val);
                    end while ((val & p_mask) !== p_val);
                end
            end
        end
        $fclose(fd);
        $display("Preamble complete");

        // Configure single-stream command sequencer.
        axil_write(REG_SEQ_OWNER,       SEQ_OWNER_1STRM);
        axil_write(REG_SEQ_WIN_BASE_LO, WIN_BASE[31:0]);
        axil_write(REG_SEQ_WIN_BASE_HI, WIN_BASE[63:32]);
        axil_write(REG_SEQ_WIN_SIZE,    WIN_BYTES[31:0]);
        axil_write(REG_SEQ_S0_RING_LO,  WIN_BASE[31:0] + RING0_OFF[31:0]);
        axil_write(REG_SEQ_S0_RING_HI,  WIN_BASE[63:32]);
        axil_write(REG_SEQ_S0_RING_SIZE, RING0_ENTRIES[31:0]);
        axil_write(REG_SEQ_S0_NOTIFY_LO, WIN_BASE[31:0] + REC0_OFF[31:0]);
        axil_write(REG_SEQ_S0_NOTIFY_HI, WIN_BASE[63:32]);
        axil_read(REG_SEQ_ERR, val);
        if (val !== 32'd0) $fatal(1, "Sequencer rejected configuration: err=0x%08h", val);

        axil_read(REG_SEQ_S0_RING_HEAD, tail0);
        axil_write(REG_KRNL_STATUS, GR_ALL_MASK);
        axil_write(REG_SEQ_CTRL, 32'd1);
        axil_read(REG_SEQ_ERR, val);
        if (val !== 32'd0) $fatal(1, "Sequencer failed to enable: err=0x%08h", val);

        have_seq = 0;
        last_seq = 32'd0;

        // Run all kit segments.
        fd = $fopen("seg_lens.txt", "r");
        words_fd = $fopen("seg_words.hex", "r");
        if (fd == 0 || words_fd == 0) $fatal(1, "Cannot open segment files");
        rc = $fscanf(fd, "%d\n", num_segs);
        if (rc != 1 || num_segs < 1) $fatal(1, "Invalid seg_lens.txt");

        for (s_idx = 0; s_idx < num_segs; s_idx = s_idx + 1) begin
            integer push_n;
            logic [31:0] end_val;
            bit seg_done;
            integer wait_polls;

            rc = $fscanf(fd, "%d\n", s_len);
            if (rc != 1 || s_len < 1 || s_len > 4096)
                $fatal(1, "Invalid segment %0d length: %0d", s_idx, s_len);
            for (wi = 0; wi < s_len; wi = wi + 1) begin
                rc = $fscanf(words_fd, "%h\n", seg_words[wi]);
                if (rc != 1) $fatal(1, "Short seg_words.hex at seg=%0d word=%0d", s_idx, wi);
            end
            end_val = seg_words[s_len - 1][63:32];
            poison_record();

            if (s_len <= DIRECT_LIMIT) begin
                push_n = s_len;
                do begin
                    axil_read(REG_SEQ_S0_RING_HEAD, head0);
                end while ((RING0_ENTRIES - integer'(tail0 - head0)) < push_n);
                for (wi = 0; wi < s_len; wi = wi + 1)
                    u_host_mem.write_u64(RING0_OFF + ((tail0 + wi) % RING0_ENTRIES) * 8, seg_words[wi]);
            end else begin
                integer body_len;
                integer woff;
                push_n = 2;
                body_len = s_len - 1;
                woff = CALL_OFF / 8;
                do begin
                    axil_read(REG_SEQ_S0_RING_HEAD, head0);
                end while ((RING0_ENTRIES - integer'(tail0 - head0)) < push_n);
                for (wi = 0; wi < body_len; wi = wi + 1)
                    u_host_mem.write_u64(CALL_OFF + wi * 8, seg_words[wi]);
                u_host_mem.write_u64(RING0_OFF + ((tail0 + 0) % RING0_ENTRIES) * 8,
                                     seq_word(OP_CALL, body_len[7:0], body_len[23:8], woff[31:0]));
                u_host_mem.write_u64(RING0_OFF + ((tail0 + 1) % RING0_ENTRIES) * 8,
                                     seg_words[s_len - 1]);
            end

            tail0 = tail0 + push_n[31:0];
            axil_write(REG_SEQ_S0_RING_TAIL, tail0);

            seg_done = 0;
            wait_polls = 0;
            while (!seg_done) begin
                logic [63:0] r0, r1, r7;
                logic [31:0] rseq, rlast_seq, rval, rstatus;
                repeat (16) @(posedge ap_clk);
                r0 = u_host_mem.read_u64(REC0_OFF + 0);
                r1 = u_host_mem.read_u64(REC0_OFF + 8);
                r7 = u_host_mem.read_u64(REC0_OFF + 56);
                rseq      = r0[63:32];
                rlast_seq = r7[63:32];
                rval      = r0[31:0];
                rstatus   = r1[63:32];
                if (rseq == rlast_seq && rseq != SENTINEL_FIRST && (!have_seq || rseq != last_seq)) begin
                    have_seq = 1;
                    last_seq = rseq;
                    if (((rstatus >> 8) & 32'h3) != 32'd0)
                        $fatal(1, "MIC error in record for segment %0d: status=0x%08h", s_idx, rstatus);
                    if (rstatus[2]) begin
                        if (rval !== end_val)
                            $fatal(1, "Segment %0d END mismatch: got=0x%08h want=0x%08h", s_idx, rval, end_val);
                        seg_done = 1;
                    end
                end
                wait_polls++;
                if (wait_polls > 200000) begin
                    logic [31:0] st, err, epc, einfo, ret;
                    axil_read(REG_SEQ_STATUS, st);
                    axil_read(REG_SEQ_ERR, err);
                    axil_read(REG_SEQ_ERR_PC, epc);
                    axil_read(REG_SEQ_ERR_INFO, einfo);
                    axil_read(REG_SEQ_S0_RETIRED, ret);
                    $fatal(1, "Segment %0d timeout: st=0x%08h err=0x%08h pc=%0d info=0x%08h ret=%0d",
                           s_idx, st, err, epc, einfo, ret);
                end
            end

            axil_read(REG_SEQ_ERR, val);
            if (val !== 32'd0) $fatal(1, "Sequencer error after segment %0d: 0x%08h", s_idx, val);
            axil_read(REG_SEQ_S0_RETIRED, val);
            $display("SEG %0d/%0d PASS words=%0d retired=%0d", s_idx + 1, num_segs, s_len, val);
        end
        $fclose(fd);
        $fclose(words_fd);

        axil_write(REG_SEQ_CTRL, 32'd0);

        // Verify all output regions byte-for-byte against golden bytes and dump actuals.
        checks_fd = $fopen("checks.txt", "r");
        exp_fd    = $fopen("expect_bytes.hex", "r");
        dump_fd   = $fopen("actual_bytes.hex", "w");
        if (checks_fd == 0 || exp_fd == 0 || dump_fd == 0)
            $fatal(1, "Cannot open check/expect/actual files");

        failed_checks = 0;
        check_count   = 0;
        total_bytes   = 0;
        while (!$feof(checks_fd)) begin
            rc = $fscanf(checks_fd, "%d %d %s\n", ck_off, ck_bytes, ck_name);
            if (rc == 3) begin
                bad_bytes = 0;
                for (bi = 0; bi < ck_bytes; bi = bi + 1) begin
                    rc = $fscanf(exp_fd, "%h\n", exp_b);
                    if (rc != 1) $fatal(1, "Short expect_bytes.hex in %s", ck_name);
                    got_b = u_ddr_mem.read_byte(ck_off + bi);
                    $fwrite(dump_fd, "%02x\n", got_b);
                    if (got_b !== exp_b) begin
                        if (bad_bytes == 0)
                            $display("CHECK_FAIL %s byte=%0d got=0x%02x want=0x%02x",
                                     ck_name, bi, got_b, exp_b);
                        bad_bytes = bad_bytes + 1;
                    end
                    total_bytes = total_bytes + 1;
                end
                if (bad_bytes != 0) failed_checks = failed_checks + 1;
                check_count = check_count + 1;
            end
        end
        $fclose(checks_fd);
        $fclose(exp_fd);
        $fclose(dump_fd);

        if (failed_checks != 0)
            $fatal(1, "T_ACCEL_SELFTEST_SIM_FAIL failed_checks=%0d/%0d", failed_checks, check_count);

        $display("T_ACCEL_SELFTEST_SIM_PASS segments=%0d checks=%0d bytes=%0d",
                 num_segs, check_count, total_bytes);
        $finish;
    end
endmodule
