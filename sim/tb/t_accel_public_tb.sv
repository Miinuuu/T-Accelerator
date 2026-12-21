`timescale 1ns/1ps

// Black-box XSim smoke testbench for the encrypted T-Accelerator kernel top.
// Uses only external top-level ports (no internal hierarchy probing).
module t_accel_public_tb;
    localparam integer S_AXI_ADDR_WIDTH = 16;
    localparam integer S_AXI_DATA_WIDTH = 32;

    localparam [S_AXI_ADDR_WIDTH-1:0] REG_ENGINE_STATE_ID = 16'h0024;
    localparam [S_AXI_ADDR_WIDTH-1:0] REG_SEQ_ID          = 16'h5800;
    localparam [S_AXI_ADDR_WIDTH-1:0] REG_SEQ_STATUS      = 16'h5808;
    localparam [S_AXI_ADDR_WIDTH-1:0] REG_SEQ_ERR         = 16'h580c;
    localparam [S_AXI_ADDR_WIDTH-1:0] REG_SEQ_OWNER       = 16'h5820;
    localparam [S_AXI_ADDR_WIDTH-1:0] REG_SEQ_WDOG        = 16'h5824;

    localparam [31:0] EXPECT_ENGINE_STATE_ID = 32'h47525331; // "GRS1"
    localparam [31:0] EXPECT_SEQ_ID          = 32'h53455131; // "SEQ1"
    localparam [31:0] SEQ_OWNER_1STREAM      = 32'h000007f9;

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

    wire m01_axi_awvalid;
    wire m01_axi_arvalid;
    wire mhost_axi_awvalid;
    wire mhost_axi_arvalid;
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

        .m01_axi_awvalid       (m01_axi_awvalid),
        .m01_axi_awready       (1'b1),
        .m01_axi_wready        (1'b1),
        .m01_axi_bid           (4'd0),
        .m01_axi_bresp         (2'd0),
        .m01_axi_bvalid        (1'b0),
        .m01_axi_arvalid       (m01_axi_arvalid),
        .m01_axi_arready       (1'b1),
        .m01_axi_rid           (4'd0),
        .m01_axi_rdata         (512'd0),
        .m01_axi_rresp         (2'd0),
        .m01_axi_rlast         (1'b0),
        .m01_axi_rvalid        (1'b0),

        .mhost_axi_awvalid     (mhost_axi_awvalid),
        .mhost_axi_awready     (1'b0),
        .mhost_axi_wready      (1'b0),
        .mhost_axi_bid         (1'b0),
        .mhost_axi_bresp       (2'd0),
        .mhost_axi_bvalid      (1'b0),
        .mhost_axi_arvalid     (mhost_axi_arvalid),
        .mhost_axi_arready     (1'b0),
        .mhost_axi_rid         (1'b0),
        .mhost_axi_rdata       (512'd0),
        .mhost_axi_rresp       (2'd0),
        .mhost_axi_rlast       (1'b0),
        .mhost_axi_rvalid      (1'b0),

        .interrupt             (interrupt)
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
                if (timeout > 100) $fatal(1, "AXI-Lite AR timeout at 0x%04h", addr);
            end while (!s_axi_control_arready);
            s_axi_control_arvalid <= 1'b0;

            timeout = 0;
            while (!s_axi_control_rvalid) begin
                @(posedge ap_clk);
                timeout++;
                if (timeout > 100) $fatal(1, "AXI-Lite R timeout at 0x%04h", addr);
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
                if (timeout > 100) $fatal(1, "AXI-Lite AW/W timeout at 0x%04h", addr);
            end

            timeout = 0;
            while (!s_axi_control_bvalid) begin
                @(posedge ap_clk);
                timeout++;
                if (timeout > 100) $fatal(1, "AXI-Lite B timeout at 0x%04h", addr);
            end
            if (s_axi_control_bresp !== 2'b00)
                $fatal(1, "AXI-Lite BRESP error %b at 0x%04h", s_axi_control_bresp, addr);
        end
    endtask

    task automatic check_idle_bus(input string phase);
        if (interrupt !== 1'b0)
            $fatal(1, "Idle interrupt asserted (%b) during %s", interrupt, phase);
        if (m01_axi_awvalid !== 1'b0 || m01_axi_arvalid !== 1'b0)
            $fatal(1, "Spurious m01_axi request during %s", phase);
        if (mhost_axi_awvalid !== 1'b0 || mhost_axi_arvalid !== 1'b0)
            $fatal(1, "Spurious mhost_axi request during %s", phase);
    endtask

    logic [31:0] val;
    logic [31:0] orig_owner;

    initial begin
        repeat (16) @(posedge ap_clk);
        ap_rst_n = 1'b1;
        repeat (16) @(posedge ap_clk);
        check_idle_bus("post-reset");

        axil_read(REG_ENGINE_STATE_ID, val);
        if (val !== EXPECT_ENGINE_STATE_ID)
            $fatal(1, "Unexpected ENGINE_STATE_ID: got 0x%08h expected 0x%08h", val, EXPECT_ENGINE_STATE_ID);

        axil_read(REG_SEQ_ID, val);
        if (val !== EXPECT_SEQ_ID)
            $fatal(1, "Unexpected SEQ_ID: got 0x%08h expected 0x%08h", val, EXPECT_SEQ_ID);

        axil_read(REG_SEQ_ERR, val);
        if (val !== 32'h0)
            $fatal(1, "Unexpected non-zero SEQ_ERR: 0x%08h", val);

        axil_read(REG_SEQ_WDOG, val);
        if (val === 32'h0 || ^val === 1'bx)
            $fatal(1, "Invalid SEQ_WDOG: 0x%08h", val);

        axil_read(REG_SEQ_STATUS, val);
        if ((val & 32'h0000_0277) !== 32'h0 || val[8] !== 1'b1)
            $fatal(1, "Sequencer not clean/quiescent after reset: 0x%08h", val);

        axil_read(REG_SEQ_OWNER, orig_owner);
        axil_write(REG_SEQ_OWNER, SEQ_OWNER_1STREAM);
        axil_read(REG_SEQ_OWNER, val);
        if (val !== SEQ_OWNER_1STREAM)
            $fatal(1, "SEQ_OWNER readback mismatch: got 0x%08h expected 0x%08h", val, SEQ_OWNER_1STREAM);
        axil_write(REG_SEQ_OWNER, orig_owner);
        axil_read(REG_SEQ_OWNER, val);
        if (val !== orig_owner)
            $fatal(1, "SEQ_OWNER restore mismatch: got 0x%08h expected 0x%08h", val, orig_owner);

        repeat (16) @(posedge ap_clk);
        check_idle_bus("post-csr");

        $display("T_ACCEL_PUBLIC_SIM_PASS engine_id=0x%08h seq_id=0x%08h owner_rw=1 idle=1",
                 EXPECT_ENGINE_STATE_ID, EXPECT_SEQ_ID);
        $finish;
    end
endmodule
