require File.expand_path(File.dirname(__FILE__) + '/../spec_helper.rb')
require 'open3'

describe "Chunked parser" do
  before(:all) do
    @final = [{"abc" => 123}, {"def" => 456}]
  end

  before(:each) do
    @callback = lambda { |hash|
      # no-op
    }
    @parser = Yajl::Parser.new
    @parser.on_parse_complete = @callback
  end

  it "should parse a single chunk" do
    expect(@callback).to receive(:call).with(@final)
    @parser << '[{"abc": 123},{"def": 456}]'
  end

  it "should parse a single chunk, 3 times" do
    expect(@callback).to receive(:call).with(@final).exactly(3).times
    @parser << '[{"abc": 123},{"def": 456}]'
    @parser << '[{"abc": 123},{"def": 456}]'
    @parser << '[{"abc": 123},{"def": 456}]'
  end

  it "yields each completed record once across every split, including inside an escape or comment" do
    input = %q|{"a":[1,2, 999999999,0,3.5]}/* gap */[{"b":"\u2603"}]{}[] 3.25 {"c":"é"}|.b
    expected = [{"a" => [1, 2, 999999999, 0, 3.5]}, [{"b" => "☃"}], {}, [], 3.25, {"c" => "é"}]
    (1...input.bytesize).each do |i|
      values = []
      parser = Yajl::Parser.new
      parser.on_parse_complete = lambda { |v| values << v }
      parser << input.byteslice(0, i)
      parser << input.byteslice(i, input.bytesize)
      expect(values).to eq(expected)
    end
  end

  it "only publishes finished containers when a later record is partial or malformed" do
    values = []
    @parser.on_parse_complete = lambda { |v| values << v }
    @parser << '{"a":1}{"b":[{"c":2},'
    expect(values).to eq([{"a" => 1}])
    expect { @parser << '3]}{"bad":[1,]}' }.to raise_error(Yajl::ParseError)
    expect(values).to eq([{"a" => 1}, {"b" => [{"c" => 2}, 3]}])
  end

  it "stops at a callback exception before parsing the next record" do
    seen = []
    expect do
      @parser.parse(StringIO.new('[1,2]{"a":3}')) do |value|
        seen << value
        raise "stop"
      end
    end.to raise_error(RuntimeError, "stop")
    expect(seen).to eq([[1, 2]])
  end

  it "should parse in two chunks" do
    expect(@callback).to receive(:call).with(@final)
    @parser << '[{"abc": 123},'
    @parser << '{"def": 456}]'
  end

  it "should parse in 2 chunks, twice" do
    expect(@callback).to receive(:call).with(@final).exactly(2).times
    @parser << '[{"abc": 123},'
    @parser << '{"def": 456}]'
    @parser << '[{"abc": 123},'
    @parser << '{"def": 456}]'
  end

  it "should parse 2 JSON strings, in 3 chunks" do
    expect(@callback).to receive(:call).with(@final).exactly(2).times
    @parser << '[{"abc": 123},'
    @parser << '{"def": 456}][{"abc": 123},{"def":'
    @parser << ' 456}]'
  end

  it "should parse 2 JSON strings in 1 chunk" do
    expect(@callback).to receive(:call).with(@final).exactly(2).times
    @parser << '[{"abc": 123},{"def": 456}][{"abc": 123},{"def": 456}]'
  end

  it "should parse 2 JSON strings from an IO" do
    expect(@callback).to receive(:call).with(@final).exactly(2).times
    @parser.parse(StringIO.new('[{"abc": 123},{"def": 456}][{"abc": 123},{"def": 456}]'))
  end

  it "should parse a JSON string an IO and fire callback once" do
    expect(@callback).to receive(:call).with(@final)
    @parser.parse(StringIO.new('[{"abc": 123},{"def": 456}]'))
  end

  it "should parse twitter_stream.json and fire callback 430 times" do
    path = File.expand_path(File.dirname(__FILE__) + '/../../benchmark/subjects/twitter_stream.json')
    json = File.new(path, 'r')
    expect(@callback).to receive(:call).exactly(430).times
    expect {
      @parser.parse(json)
    }.not_to raise_error
  end

  it "should parse twitter_stream.json and fire callback 430 times, with a block as the callback" do
    path = File.expand_path(File.dirname(__FILE__) + '/../../benchmark/subjects/twitter_stream.json')
    json = File.new(path, 'r')
    expect(@callback).to receive(:call).exactly(0).times
    @parser.on_parse_complete = nil
    expect {
      times = 0
      @parser.parse(json) do |hsh|
        times += 1
      end
      expect(times).to eql(430)
    }.not_to raise_error
  end

  it "should raise a Yajl::ParseError error if multiple JSON strings were found when no on_parse_complete callback assigned" do
    path = File.expand_path(File.dirname(__FILE__) + '/../../benchmark/subjects/twitter_stream.json')
    json = File.new(path, 'r')
    @parser.on_parse_complete = nil
    expect(@callback).to receive(:call).exactly(0).times
    expect {
      @parser.parse(json)
    }.to raise_error(Yajl::ParseError)
  end

  ['"s"', 'null', 'true', '7 '].each do |json|
    it "should let a callback feed its own parser when given #{json}" do
      first = Yajl::Parser.parse(json)
      values = []
      parser = Yajl::Parser.new
      parser.on_parse_complete = lambda do |value|
        values << value
        parser << '{"n":[1,2]} ' * 20 if values.size == 1
      end
      parser << json
      parser << '[3]'
      expect(values).to eq([first] + [{"n" => [1, 2]}] * 20 + [[3]])
    end
  end

  [
    ["closes the array it was given", '[1] ', ']', [1]],
    ["closes it and stops partway through a number", '[1] [2]', ']7', [1]],
    ["isn't valid", 'null ]', '}', nil],
  ].each do |what, json, more, first|
    it "should not abort when a callback feeds its own parser input that #{what}" do
      values = []
      parser = Yajl::Parser.new
      parser.on_parse_complete = lambda do |value|
        values << value
        begin
          parser << more if values.size == 1
        rescue Yajl::ParseError
        end
      end
      parser << json
      parser << ' '
      expect(values).to eq([first])
    end
  end

  it "should keep hold of its input and block while the GC compacts" do
    # Ruby 3.2 corrupts Strings under this much compaction without any help, and 3.1 crashes on Windows.
    broken = RUBY_VERSION.start_with?("3.2.") || (RUBY_VERSION.start_with?("3.1.") && RUBY_PLATFORM.include?("mingw"))
    skip "no usable GC.auto_compact on this Ruby" if !GC.respond_to?(:auto_compact=) || broken

    # In another process because that has less for GC.stress to go through.
    script = <<-'RUBY'
      begin
        GC.auto_compact = true
      rescue NotImplementedError
        exit
      end
      GC.stress = true
      60.times do |i|
        values = []
        Yajl::Parser.parse("[#{i}]") { |value| values << value }
        parser = Yajl::Parser.new
        parser.on_parse_complete = lambda { |value| values << value; raise "stop" if value == "first" }
        begin
          parser << '"first"'
        rescue RuntimeError
        end
        parser << "[#{i},#{i}]"
        abort "got #{values.inspect}" if values != [[i], "first", [i, i]]
      end
    RUBY
    lib = $LOAD_PATH.find { |dir| File.exist?(File.join(dir, 'yajl.rb')) }
    output, status = Open3.capture2e(RbConfig.ruby, "-W0", "-I", lib, "-ryajl", "-", :stdin_data => script)
    expect([output, status.success?]).to eq(["", true])
  end

  it "should keep parsing after GC compaction moves the parser between chunks" do
    skip "no GC.compact on this Ruby" unless GC.respond_to?(:compact)
    results = []
    # Held only by another object, so that compaction is free to move it.
    holder = Object.new
    holder.instance_variable_set(:@parser, Yajl::Parser.new)
    holder.instance_variable_get(:@parser).on_parse_complete = lambda { |obj| results << obj }
    holder.instance_variable_get(:@parser) << '[{"abc": 123},'
    begin
      if GC.respond_to?(:verify_compaction_references)
        begin
          GC.verify_compaction_references(expand_heap: true, toward: :empty)
        rescue ArgumentError
          GC.verify_compaction_references(toward: :empty)
        end
      else
        GC.compact
      end
    rescue NotImplementedError
      skip "GC compaction isn't supported on this platform"
    end
    holder.instance_variable_get(:@parser) << '{"def": 456}]'
    expect(results).to eq([@final])
  end
end
