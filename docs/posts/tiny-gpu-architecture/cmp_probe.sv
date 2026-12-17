module cmp_probe;
    reg clk = 0;
    reg [7:0] left, right;
    wire [7:0] flags;
    integer first, second;
    integer equal_total = 0, unequal_total = 0;

    alu instance_alu(.clk(clk), .reset(1'b0), .enable(1'b1), .core_state(3'b101),
        .decoded_alu_arithmetic_mux(2'b00), .decoded_alu_output_mux(1'b1),
        .rs(left), .rt(right), .alu_out(flags));
    initial begin
        for (first=0; first<256; first=first+1) begin
            for (second=0; second<256; second=second+1) begin
                left = first;
                right = second;
                #1 clk = 1;
                #1 clk = 0;
                if (flags !== (first == second ? 8'd2 : 8'd4)) $fatal(1, "unexpected flags");
                if (first == second) equal_total = equal_total + 1;
                else unequal_total = unequal_total + 1;
                if (second == 2 && first > 0 && first < 4) $display("%0d %0d %b", first, second, flags[2:0]);
            end
        end
        $display("010=%0d,100=%0d", equal_total, unequal_total);
    end
endmodule
